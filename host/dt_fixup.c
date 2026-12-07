#include "dt_fixup.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* See dt_fixup.h. A background thread (hv_dt_fixup_run) scans guest RAM while
   iBoot runs, so a pass over even 8 GB never stalls the guest's CPU. It looks
   two ways: the tree's magic (page-aligned anywhere, 16-byte aligned in the low
   heap), and the exact address boot_args names (DeviceTreeP) — the final blob
   the kernel takes, wherever iBoot put it. Once boot_args names it, that one
   blob is re-patched every millisecond until the caller stops us at the first
   GPU frame, by which point the kernel has the tree in its registry. */

#define STOCK_NAME "Apple Virtual Machine 1"
#define STOCK_MODEL "VirtualMac2,1"
#define STOCK_SOC "Apple M1 (Virtual)"
#define SCAN_WINDOW (256ull << 20)
#define SCAN_EVERY 0.05
#define GIVE_UP 120.0

static uint8_t *ram;
static uint64_t ram_size, ram_base;
static char want_name[32], want_model[32], want_soc[32];
static _Atomic int active; /* the scan thread reads it; stop() clears it from the guest thread */
static _Atomic int scan_busy; /* 1 while the scan thread runs; stop() waits for it to clear, so
                                 the RAM it scans is never freed under it (a restart tore the
                                 machine down while the thread still read ram -> SIGSEGV) */
static int total_changed, diag;
static double started, last_pass;
static uint64_t tracked[8];
static int ntracked;
static uint64_t final_off, final_len; /* the tree boot_args names, once known */
static int have_final, final_adt; /* final_adt: Apple's magic-less ADT, not an FDT blob */
static uint8_t *ba_len_slot; /* boot_args q-word holding the final tree's length, once known */
static uint64_t passes, magic_seen, magic_valid, string_hits; /* what the scan saw, for the stop summary */
static int magic_logged, ba_logged;

static void wait_thread_done(void);

static double now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t be32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* A flattened device tree (v17 header), whole within avail. */
static int is_dtb(const uint8_t *b, uint64_t avail) {
    if (avail < 40 || be32(b) != 0xd00dfeed) return 0;
    uint32_t total = be32(b + 4), off_struct = be32(b + 8), off_strings = be32(b + 12);
    uint32_t version = be32(b + 20), size_strings = be32(b + 32), size_struct = be32(b + 36);
    if (version < 16 || version > 18 || total < 40 || total > (1u << 20) || total > avail) return 0;
    return off_struct < total && off_strings < total && size_struct <= total - off_struct &&
           size_strings <= total - off_strings;
}

/* A shorter string is NUL-padded to the property's length: the tree is edited
   in place, and device-tree strings are read as C strings. The slot may be
   larger than the stock string (a fixed-size field), so only its prefix needs
   to match. Only the stock value is replaced, so another pass changes nothing,
   and a value iBoot put back is replaced again. */
static int replace(uint8_t *data, uint32_t len, const char *stock, const char *want) {
    uint32_t sl = (uint32_t)strlen(stock), n = (uint32_t)strlen(want) + 1;
    if (n > len || len < sl || memcmp(data, stock, sl)) return 0;
    if (len > sl && data[sl] != 0) return 0; /* the stock string must end here */
    memcpy(data, want, n);
    memset(data + n, 0, len - n);
    return 1;
}

/* The root's vmm-present is what makes the guest kernel report
   kern.hv_vmm_present=1: XNU reads it with IODTGetDefault("vmm-present", ...)
   (bsd/kern/hvg_sysctl.c). A real Mac has no such property, so the sysctl
   answers 0; Apple's sign-in / attestation chain reads a 1 as "this is a VM"
   and refuses the Apple ID. Zeroing the value — the property keeps its name,
   size and type — makes the guest answer 0, like real hardware. Idempotent: a
   later pass sees 0 and does nothing, and a value iBoot puts back is zeroed
   again by the re-patch loop. */
static int vmm_logged;
static int zero_vmm(uint8_t *data, uint32_t len) {
    if (len < 4 || be32(data) == 0) return 0;
    memset(data, 0, 4);
    if (!vmm_logged) {
        vmm_logged = 1;
        fprintf(stderr, "hengevm: device tree: zeroed vmm-present; the guest will report kern.hv_vmm_present=0, like real hardware\n");
    }
    return 1;
}

/* The virtual platform stamps its SKU into more strings than the two the
   config region reaches: product-type fields carry "VirtualMac2,1", the
   sub-type fields a VM code, model-number an order number of its own, and
   product-description literally says "virtual machine ...". All of them are
   readable out of the registry (system_profiler, ioreg, sysctl
   hw.itemap_properties.*), so they are rewritten to the guest's identity in
   place. Substring match, because one value may hold several strings. */
static int replace_sub(uint8_t *data, uint32_t len, const char *stock, const char *want) {
    uint32_t sl = (uint32_t)strlen(stock), n = (uint32_t)strlen(want) + 1;
    if (n > sl || len < sl) return 0;
    int c = 0;
    for (uint32_t i = 0; i + sl <= len; i++) {
        if (memcmp(data + i, stock, sl)) continue;
        memcpy(data + i, want, n);
        memset(data + i + n, 0, sl - n); /* no fragment of the stock string survives */
        c++;
        i += sl - 1;
    }
    return c;
}

/* What a real Mac of this model reports where the VM stamps its SKU; models
   without an entry keep their stock values (better a gap than a guess). */
static const struct { const char *model, *model_number, *description; } REAL_MAC[] = {
    { "iMac21,1", "M1R33ZD/A", "iMac (24-inch, M1, 2021)" },
};

static int vm_strings(const char *name, uint8_t *data, uint32_t len) {
    if (!want_model[0]) return 0;
    int c = 0;
    if (!strcmp(name, "sub-product-type") || !strcmp(name, "fdr-product-type") ||
        !strcmp(name, "target-sub-type") || !strcmp(name, "unique-model")) {
        c += replace_sub(data, len, "VirtualMac2,1", want_model);
        c += replace_sub(data, len, "VMA2MACOSAP", want_model);
    } else if (!strcmp(name, "model-number") || !strcmp(name, "product-description")) {
        for (size_t i = 0; i < sizeof REAL_MAC / sizeof REAL_MAC[0]; i++) {
            if (strcmp(want_model, REAL_MAC[i].model)) continue;
            if (!strcmp(name, "model-number"))
                c += replace(data, len, "VM001D/A", REAL_MAC[i].model_number);
            else
                c += replace(data, len, "virtual machine for ARM-v8.4 with Apple Silicon extensions",
                             REAL_MAC[i].description);
        }
    }
    return c;
}

/* One mismatch is worth the whole story: the slot's real size and value say
   whether the firmware differs from what this expects. A value already rewritten
   is not a mismatch. */
static void mismatch(const char *prop, const uint8_t *data, uint32_t len, const char *stock, const char *want) {
    if (diag) return;
    uint32_t wl = (uint32_t)strlen(want) + 1;
    if (len >= wl && memcmp(data, want, wl) == 0) return;
    diag = 1;
    fprintf(stderr, "hengevm: device tree: %s is %u bytes \"%.*s\" (stock \"%s\", wanted \"%s\"); leaving it\n",
            prop, len, (int)(len < 60 ? len : 60), (const char *)data, stock, want);
}

/* Apple's ADT (m1n1 proxyclient/m1n1/adt.py): no magic. A node is {u32 prop_count,
   u32 child_count, prop_count properties, child_count child nodes}; a property is
   {char name[32], u32 size, u8 value[size & 0x7fffffff]}, each property 4-aligned.
   Node names are stored as a property named "name". Patch identity properties by
   name and stock value — "model" by name leaves the "compatible" array (driver
   matching) alone. Returns bytes consumed, 0 on error. */

/* Read a node's name from its "name" property. Returns pointer to the name or NULL. */
static const char *adt_node_name(const uint8_t *p, uint64_t avail) {
    if (avail < 8) return NULL;
    uint32_t nprop = le32(p);
    if (nprop > 4096) return NULL;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return NULL;
        const char *pname = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return NULL;
        if (memchr(pname, 0, 32) && !strcmp(pname, "name"))
            return (const char *)(p + off);
        off += (size + 3) & ~3u;
    }
    return NULL;
}

/* Find a node by path (e.g., "/arm-io"). Returns pointer to the node or NULL.
   Also sets *out_off to the node's offset from the tree start. */
static uint64_t adt_walk(uint8_t *p, uint64_t avail, int depth, int *changed); /* forward decl */

static uint8_t *adt_find_path(uint8_t *root, uint64_t avail, const char *path, uint64_t *out_off) {
    if (!path || path[0] != '/') return NULL;
    uint8_t *cur = root;
    uint64_t cur_off = 0;
    const char *p = path + 1; /* skip leading '/' */
    while (*p) {
        const char *slash = strchr(p, '/');
        uint32_t namelen = slash ? (uint32_t)(slash - p) : (uint32_t)strlen(p);
        if (namelen > 31) return NULL;
        char name[32];
        memcpy(name, p, namelen);
        name[namelen] = 0;
        /* Walk children of cur to find one with this name */
        if (cur_off + 8 > avail) return NULL;
        uint32_t nprop = le32(cur), nchild = le32(cur + 4);
        if (nprop > 4096 || nchild > 4096) return NULL;
        uint64_t off = 8;
        for (uint32_t i = 0; i < nprop; i++) {
            if (off + 36 > avail) return NULL;
            uint32_t size = le32(cur + off + 32) & 0x7fffffff;
            off += 36;
            if (size > avail - off) return NULL;
            off += (size + 3) & ~3u;
        }
        int found = 0;
        int dummy_changed = 0;
        for (uint32_t i = 0; i < nchild; i++) {
            if (cur_off + off >= avail) return NULL;
            uint8_t *child = cur + off;
            const char *cname = adt_node_name(child, avail - (cur_off + off));
            if (cname && !strcmp(cname, name)) {
                cur = child;
                cur_off += off;
                found = 1;
                break;
            }
            /* Skip this child to find the next */
            uint64_t child_size = adt_walk(child, avail - (cur_off + off), 0, &dummy_changed);
            if (!child_size) return NULL;
            off += child_size;
        }
        if (!found) return NULL;
        p = slash ? slash + 1 : p + namelen;
    }
    if (out_off) *out_off = cur_off;
    return cur;
}

static uint64_t adt_walk(uint8_t *p, uint64_t avail, int depth, int *changed) {
    if (depth > 64 || avail < 8) return 0;
    uint32_t nprop = le32(p), nchild = le32(p + 4);
    if (nprop > 4096 || nchild > 4096) return 0;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return 0;
        const char *name = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        if (memchr(name, 0, 32)) {
            if (want_model[0] && !strcmp(name, "model"))
                *changed += replace(p + off, size, STOCK_MODEL, want_model);
            else if (want_name[0] && !strcmp(name, "product-name"))
                *changed += replace(p + off, size, STOCK_NAME, want_name);
            else if (want_soc[0] && !strcmp(name, "product-soc-name"))
                *changed += replace(p + off, size, STOCK_SOC, want_soc);
            else if (!strcmp(name, "vmm-present")) {
                if (!getenv("HV_VMM_KEEP")) *changed += zero_vmm(p + off, size);
            }
            *changed += vm_strings(name, p + off, size);
        }
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < nchild; i++) {
        if (off >= avail) return 0;
        uint64_t used = adt_walk(p + off, avail - off, depth + 1, changed);
        if (!used) return 0;
        off += used;
    }
    return off;
}

/* Field ground truth, once per boot: log what the firmware's own tree says
   about interrupts — the numbers the guest's devices fire on, whose controller
   they name, and where the controller sits — so the SEP node's IRQ encoding is
   checked against the tree itself instead of inferred from mainline QEMU and
   jprx's dt_fixup. The log is the deliverable; nothing here edits the tree. */
static int dt_dumped;
static int dt_dump_count = -1; /* children logged; -1: not run / no /arm-io */

int hv_dt_dump_count(void) { return dt_dump_count; }

/* The value of a node's property `want`, or NULL; sets *out_size when found. */
static const uint8_t *adt_prop_value(const uint8_t *p, uint64_t avail, const char *want, uint32_t *out_size) {
    if (avail < 8) return NULL;
    uint32_t nprop = le32(p);
    if (nprop > 4096) return NULL;
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return NULL;
        const char *pname = (const char *)(p + off);
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return NULL;
        if (memchr(pname, 0, 32) && !strcmp(pname, want)) {
            if (out_size) *out_size = size;
            return p + off;
        }
        off += (size + 3) & ~3u;
    }
    return NULL;
}

static void dump_prop(const char *path, const char *pname, const uint8_t *v, uint32_t size) {
    int str = size && v[0] >= 0x20 && v[0] < 0x7f; /* a string property */
    fprintf(stderr, "hengevm: dt-dump: %s: %s = %u B:", path, pname, size);
    uint32_t n = size < 32 ? size : 32;
    for (uint32_t i = 0; i < n; i++) fprintf(stderr, " %02x", v[i]);
    if (size > 32) fprintf(stderr, " ...");
    if (!str && size && size % 4 == 0 && size <= 32) {
        fputs(" le32:", stderr);
        for (uint32_t i = 0; i < size; i += 4) fprintf(stderr, " %u", le32(v + i));
    }
    if (str) fprintf(stderr, " \"%.*s\"", (int)(size < 48 ? size : 48), (const char *)v);
    fputc('\n', stderr);
}

/* The properties that answer the IRQ question: what number a device fires on,
   whose controller it names, and what the controller counts cells in. */
static const char *const DUMP_PROPS[] = {
    "interrupts", "interrupt-parent", "device_type", "compatible", "reg",
    "AAPL,phandle", "#interrupt-cells", "dma-channels", NULL
};

/* One level of children: name, counts, and the watched properties. `max`
   bounds the log; each child's size is still walked to reach the next.
   Returns how many children were logged. */
static int dump_children(const uint8_t *node, uint64_t avail, const char *path, int max) {
    uint32_t nprop = le32(node), nchild = le32(node + 4);
    uint64_t off = 8;
    for (uint32_t i = 0; i < nprop; i++) {
        if (off + 36 > avail) return 0;
        uint32_t size = le32(node + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        off += (size + 3) & ~3u;
    }
    int logged = 0;
    for (uint32_t i = 0; i < nchild && (int)i < max; i++) {
        if (off >= avail) break;
        const char *cname = adt_node_name(node + off, avail - off);
        char cpath[128];
        snprintf(cpath, sizeof cpath, "%s/%s", path, cname ? cname : "?");
        fprintf(stderr, "hengevm: dt-dump: %s: %u props, %u children\n",
                cpath, le32(node + off), le32(node + off + 4));
        for (int pi = 0; DUMP_PROPS[pi]; pi++) {
            uint32_t vsz = 0;
            const uint8_t *v = adt_prop_value(node + off, avail - off, DUMP_PROPS[pi], &vsz);
            if (v) dump_prop(cpath, DUMP_PROPS[pi], v, vsz);
        }
        int ch = 0;
        uint64_t csize = adt_walk((uint8_t *)(node + off), avail - off, 0, &ch);
        if (!csize) break;
        off += csize;
        logged++;
    }
    return logged;
}

/* The whole dump: the root's children by name (where the controller sits),
   then /arm-io's own interrupt properties and each of its children. */
static void adt_dump_armio(uint8_t *root, uint64_t avail) {
    dt_dump_count = -1;
    uint32_t rnprop = le32(root), rnchild = le32(root + 4);
    fprintf(stderr, "hengevm: dt-dump: root: %u props, %u children\n", rnprop, rnchild);
    uint64_t off = 8;
    for (uint32_t i = 0; i < rnprop; i++) {
        if (off + 36 > avail) return;
        uint32_t size = le32(root + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return;
        off += (size + 3) & ~3u;
    }
    for (uint32_t i = 0; i < rnchild && i < 64; i++) {
        if (off >= avail) break;
        const char *cname = adt_node_name(root + off, avail - off);
        fprintf(stderr, "hengevm: dt-dump: /%s\n", cname ? cname : "?");
        int ch = 0;
        uint64_t csize = adt_walk(root + off, avail - off, 0, &ch);
        if (!csize) break;
        off += csize;
    }
    uint64_t armio_off = 0;
    uint8_t *arm_io = adt_find_path(root, avail, "/arm-io", &armio_off);
    if (!arm_io) {
        fprintf(stderr, "hengevm: dt-dump: no /arm-io in the tree\n");
        return;
    }
    uint64_t armio_avail = avail - armio_off;
    for (int pi = 0; DUMP_PROPS[pi]; pi++) {
        uint32_t vsz = 0;
        const uint8_t *v = adt_prop_value(arm_io, armio_avail, DUMP_PROPS[pi], &vsz);
        if (v) dump_prop("/arm-io", DUMP_PROPS[pi], v, vsz);
    }
    dt_dump_count = dump_children(arm_io, armio_avail, "/arm-io", 64);
}

int hv_dt_fixup_blob(uint8_t *b, uint64_t avail) {
    if (!is_dtb(b, avail)) return 0;
    uint32_t off_struct = be32(b + 8), off_strings = be32(b + 12);
    uint32_t size_strings = be32(b + 32), size_struct = be32(b + 36);
    const uint8_t *strings = b + off_strings, *stop = b + off_struct + size_struct;
    const uint8_t *p = b + off_struct;
    int depth = 0, in_product = 0, changed = 0;
    while (p + 4 <= stop) {
        uint32_t tok = be32(p);
        p += 4;
        if (tok == 9) break;    /* FDT_END */
        if (tok == 4) continue; /* FDT_NOP */
        if (tok == 1) {         /* FDT_BEGIN_NODE: name, NUL-terminated, padded to 4 */
            const uint8_t *name = p;
            while (p < stop && *p) p++;
            if (p >= stop) break;
            p++;
            p += (4 - ((uintptr_t)p & 3)) & 3;
            if (p > stop) break;
            depth++;
            if (depth == 2) in_product = !strcmp((const char *)name, "product");
            continue;
        }
        if (tok == 2) { /* FDT_END_NODE */
            if (depth == 2) in_product = 0;
            depth--;
            continue;
        }
        if (tok != 3 || p + 8 > stop) break; /* FDT_PROP: {len, nameoff, data} */
        uint32_t len = be32(p), nameoff = be32(p + 4);
        p += 8;
        if (len > (uint64_t)(stop - p) || nameoff >= size_strings ||
            !memchr(strings + nameoff, 0, size_strings - nameoff)) break;
        uint8_t *data = (uint8_t *)p;
        p += (len + 3) & ~3u;
        if (p > stop) break;
        const char *pname = (const char *)(strings + nameoff);
        if (depth == 1 && want_model[0] && !strcmp(pname, "model")) {
            int r = replace(data, len, STOCK_MODEL, want_model);
            if (r) changed += r;
            else mismatch("model", data, len, STOCK_MODEL, want_model);
        } else if (depth == 2 && in_product && want_name[0] && !strcmp(pname, "product-name")) {
            int r = replace(data, len, STOCK_NAME, want_name);
            if (r) changed += r;
            else mismatch("product-name", data, len, STOCK_NAME, want_name);
        } else if (depth == 2 && in_product && want_soc[0] && !strcmp(pname, "product-soc-name")) {
            int r = replace(data, len, STOCK_SOC, want_soc);
            if (r) changed += r;
            else mismatch("product-soc-name", data, len, STOCK_SOC, want_soc);
        } else if (!strcmp(pname, "vmm-present")) {
            /* HV_VMM_KEEP leaves the VM marker in place: the activation
               screen ("Failed to create activation request") only appeared
               once the guest believed it was hardware; keep the marker to
               skip the demand, and test the sign-in gate with it. */
            if (!getenv("HV_VMM_KEEP")) changed += zero_vmm(data, len);
        }
        changed += vm_strings(pname, data, len);
    }
    return changed;
}

int hv_dt_fixup_start(uint8_t *r, uint64_t size, uint64_t base, const char *product_name, const char *model_id,
                      const char *soc_name) {
    wait_thread_done(); /* never re-point ram under a thread that still reads the old one */
    ram = r;
    ram_size = size;
    ram_base = base;
    want_name[0] = want_model[0] = want_soc[0] = 0;
    active = total_changed = ntracked = have_final = final_adt = diag = 0;
    vmm_logged = 0;
    dt_dumped = 0;
    dt_dump_count = -1;
    final_off = final_len = 0;
    ba_len_slot = NULL;
    passes = magic_seen = magic_valid = string_hits = 0;
    magic_logged = ba_logged = 0;
    started = last_pass = 0;
    if (!r) return 0;
    if (product_name && *product_name) {
        if (strlen(product_name) > strlen(STOCK_NAME))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the name slot; leaving it\n", product_name);
        else snprintf(want_name, sizeof want_name, "%s", product_name);
    }
    if (model_id && *model_id) {
        if (strlen(model_id) > strlen(STOCK_MODEL))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the model slot; leaving it\n", model_id);
        else snprintf(want_model, sizeof want_model, "%s", model_id);
    }
    if (soc_name && *soc_name) {
        if (strlen(soc_name) > strlen(STOCK_SOC))
            fprintf(stderr, "hengevm: device tree: \"%s\" is longer than the chip-name slot; leaving it\n", soc_name);
        else snprintf(want_soc, sizeof want_soc, "%s", soc_name);
    }
    /* The vmm-present watch alone justifies the scan: it is the guest's VM tell,
       independent of any identity string this run asks to rewrite. */
    active = 1;
    started = now();
    if (want_name[0] || want_model[0] || want_soc[0])
        fprintf(stderr, "hengevm: device tree: watching for the guest's tree (name \"%s\", model \"%s\", chip \"%s\")\n",
                want_name[0] ? want_name : "-", want_model[0] ? want_model : "-", want_soc[0] ? want_soc : "-");
    return active;
}

/* ADT tree node for rebuild-based injection. */
typedef struct AdtNode {
    uint8_t *data;      /* raw node data in the tree */
    uint64_t size;      /* bytes consumed */
    uint32_t nprop, nchild;
    struct AdtNode **children; /* parsed children */
} AdtNode;

/* Parse an ADT node into an AdtNode structure. Returns bytes consumed, 0 on error. */
static uint64_t adt_parse_node(uint8_t *p, uint64_t avail, AdtNode *node) {
    if (avail < 8) return 0;
    node->data = p;
    node->nprop = le32(p);
    node->nchild = le32(p + 4);
    if (node->nprop > 4096 || node->nchild > 4096) return 0;
    
    uint64_t off = 8;
    for (uint32_t i = 0; i < node->nprop; i++) {
        if (off + 36 > avail) return 0;
        uint32_t size = le32(p + off + 32) & 0x7fffffff;
        off += 36;
        if (size > avail - off) return 0;
        off += (size + 3) & ~3u;
    }
    
    node->children = calloc(node->nchild, sizeof(AdtNode *));
    if (!node->children) return 0;
    
    for (uint32_t i = 0; i < node->nchild; i++) {
        if (off >= avail) return 0;
        AdtNode *child = calloc(1, sizeof(AdtNode));
        if (!child) return 0;
        uint64_t used = adt_parse_node(p + off, avail - off, child);
        if (!used) return 0;
        node->children[i] = child;
        off += used;
    }
    
    node->size = off;
    return off;
}

/* Free an AdtNode tree. */
static void adt_free_node(AdtNode *node) {
    if (!node) return;
    for (uint32_t i = 0; i < node->nchild; i++) adt_free_node(node->children[i]);
    free(node->children);
    free(node);
}

/* Serialize an AdtNode tree into a buffer. Returns bytes written, 0 on error.
   `base` is the node's own start in `buf`; padding aligns relative to it,
   matching the ADT convention (node-relative 4-alignment). */
static uint64_t adt_serialize_node(AdtNode *node, uint8_t *buf, uint8_t *base, uint64_t avail) {
    if (avail < 8) return 0;
    uint8_t *p = buf;
    
    /* Write header. */
    uint32_t nprop = node->nprop, nchild = node->nchild;
    memcpy(p, &nprop, 4); p += 4;
    memcpy(p, &nchild, 4); p += 4;
    
    /* Write properties (copy from original data). */
    uint64_t src_off = 8;
    for (uint32_t i = 0; i < node->nprop; i++) {
        if (src_off + 36 > node->size) return 0;
        uint32_t size = le32(node->data + src_off + 32) & 0x7fffffff;
        if (p + 36 + size + 4 > buf + avail) return 0;
        memcpy(p, node->data + src_off, 36 + size);
        p += 36 + size;
        while (((uint8_t *)p - base) & 3) *p++ = 0;
        src_off += 36 + ((size + 3) & ~3u);
    }
    
    /* Write children (recursive). */
    for (uint32_t i = 0; i < node->nchild; i++) {
        uint64_t used = adt_serialize_node(node->children[i], p, base, buf + avail - p);
        if (!used) return 0;
        p += used;
    }
    
    return p - buf;
}

/* Inject a SEP node into /arm-io using tree rebuild.
   Returns the new tree size in bytes on success, 0 on error or no-op.
   `room` is the bytes of RAM available at `root`; the rebuilt tree must fit. */
static uint64_t adt_inject_sep_rebuild(uint8_t *root, uint64_t avail, uint64_t room,
                                       uint64_t sep_pa, uint32_t sep_size, uint32_t irq_base) {
    if (!getenv("HV_SEP")) return 0;
    
    /* Parse the entire tree. */
    AdtNode *tree = calloc(1, sizeof(AdtNode));
    if (!tree) return 0;
    uint64_t parsed = adt_parse_node(root, avail, tree);
    if (!parsed) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed to parse tree\n");
        free(tree);
        return 0;
    }
    
    /* Find /arm-io. */
    AdtNode *arm_io = NULL;
    for (uint32_t i = 0; i < tree->nchild; i++) {
        AdtNode *child = tree->children[i];
        const char *cname = adt_node_name(child->data, child->size);
        if (cname && !strcmp(cname, "arm-io")) {
            arm_io = child;
            break;
        }
    }
    if (!arm_io) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: no /arm-io\n");
        adt_free_node(tree);
        return 0;
    }
    
    /* Check if /arm-io already has a "sep" child. */
    for (uint32_t i = 0; i < arm_io->nchild; i++) {
        const char *cname = adt_node_name(arm_io->children[i]->data, arm_io->children[i]->size);
        if (cname && !strcmp(cname, "sep")) {
            fprintf(stderr, "hengevm: device tree: /arm-io already has sep node\n");
            adt_free_node(tree);
            return 0;
        }
    }
    
    /* Build the SEP node structure. */
    #define PROP_HDR 36
    #define ALIGN4(x) (((x) + 3) & ~3u)
    
    const char *sep_name = "sep";
    const char *sep_compat = "iop-sep,ascwrap-v4";
    const char *nub_name = "iop-sep-nub";
    const char *nub_compat = "iop-nub,sep";
    /* The real hardware's sep node (ioreg on T6000) carries role/device_type
       and an interrupt-parent; the nub carries the tz image sizes the
       AppleSEPManager allocates its boot buffers from. Mirror them. */
    const char *dev_type = "sep";
    const char *role = "SEP";

    uint32_t sep_name_len = (uint32_t)strlen(sep_name) + 1;
    uint32_t sep_compat_len = (uint32_t)strlen(sep_compat) + 1;
    uint32_t iop_ver_len = 4;
    uint32_t reg_len = 16; /* two u64s */
    uint32_t irq_len = 32; /* eight u32s: four level lines, two cells each (#interrupt-cells = 2) */
    uint32_t dev_type_len = (uint32_t)strlen(dev_type) + 1;
    uint32_t role_len = (uint32_t)strlen(role) + 1;

    uint32_t sep_props_size = PROP_HDR + ALIGN4(sep_name_len) +
                              PROP_HDR + ALIGN4(sep_compat_len) +
                              PROP_HDR + ALIGN4(0) + /* aarch64 empty */
                              PROP_HDR + ALIGN4(iop_ver_len) +
                              PROP_HDR + ALIGN4(reg_len) +
                              PROP_HDR + ALIGN4(irq_len) +
                              PROP_HDR + ALIGN4(dev_type_len) +
                              PROP_HDR + ALIGN4(role_len) +
                              PROP_HDR + ALIGN4(4) + /* interrupt-parent */
                              PROP_HDR + ALIGN4(4); /* AAPL,phandle */

    uint32_t nub_name_len = (uint32_t)strlen(nub_name) + 1;
    uint32_t nub_compat_len = (uint32_t)strlen(nub_compat) + 1;
    uint32_t nub_props_size = PROP_HDR + ALIGN4(nub_name_len) + PROP_HDR + ALIGN4(nub_compat_len) +
                              4 * (PROP_HDR + ALIGN4(4)); /* tz0/tz1 sizes and their set flags */
    uint32_t nub_node_size = 8 + nub_props_size;
    uint32_t sep_node_size = 8 + sep_props_size + nub_node_size;
    
    /* The GIC's phandle, copied raw from the gic node's own property: the
       wrapper's interrupt-parent must carry the same bytes the siblings use
       (the dump shows them little-endian, e.g. 0x39 00 00 00). */
    uint8_t gic_ph[4] = {0x39, 0, 0, 0};
    for (uint32_t i = 0; i < arm_io->nchild; i++) {
        AdtNode *ch = arm_io->children[i];
        const char *cn = adt_node_name(ch->data, ch->size);
        if (cn && !strcmp(cn, "gic")) {
            uint32_t vsz = 0;
            const uint8_t *v = adt_prop_value(ch->data, ch->size, "AAPL,phandle", &vsz);
            if (v && vsz >= 4) memcpy(gic_ph, v, 4);
            break;
        }
    }

    /* Allocate buffer for the SEP node. */
    uint8_t *sep_buf = calloc(1, sep_node_size);
    if (!sep_buf) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: out of memory\n");
        adt_free_node(tree);
        return 0;
    }
    
    uint8_t *p = sep_buf;
    
    /* SEP node header: {u32 nprop=10, u32 nchild=1}. */
    uint32_t sep_nprop = 10, sep_nchild = 1;
    memcpy(p, &sep_nprop, 4); p += 4;
    memcpy(p, &sep_nchild, 4); p += 4;
    
    /* Property: name = "sep". */
    memcpy(p, "name", 4); memset(p + 4, 0, 28); p += 32;
    uint32_t sz = sep_name_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, sep_name, sep_name_len); p += sep_name_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    
    /* Property: compatible = "iop-sep,ascwrap-v4". */
    memcpy(p, "compatible", 10); memset(p + 10, 0, 22); p += 32;
    sz = sep_compat_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, sep_compat, sep_compat_len); p += sep_compat_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    
    /* Property: aarch64 (empty). */
    memcpy(p, "aarch64", 7); memset(p + 7, 0, 25); p += 32;
    sz = 0; memcpy(p, &sz, 4); p += 4;
    
    /* Property: iop-version = <1>. */
    memcpy(p, "iop-version", 11); memset(p + 11, 0, 21); p += 32;
    sz = 4; memcpy(p, &sz, 4); p += 4;
    uint32_t one = 1; memcpy(p, &one, 4); p += 4;
    
    /* Property: reg = <sep_pa sep_size>. */
    memcpy(p, "reg", 3); memset(p + 3, 0, 29); p += 32;
    sz = reg_len; memcpy(p, &sz, 4); p += 4;
    uint64_t pa = sep_pa, size = sep_size;
    memcpy(p, &pa, 8); p += 8;
    memcpy(p, &size, 8); p += 8;
    
    /* Property: interrupts, two cells per level line like the siblings. */
    memcpy(p, "interrupts", 9); memset(p + 9, 0, 23); p += 32;
    sz = irq_len; memcpy(p, &sz, 4); p += 4;
    for (uint32_t i = 0; i < 4; i++) {
        uint32_t irq = irq_base + i, zero = 0;
        memcpy(p, &irq, 4); p += 4;
        memcpy(p, &zero, 4); p += 4;
    }

    /* Property: device_type = "sep". */
    memcpy(p, "device_type", 11); memset(p + 11, 0, 21); p += 32;
    sz = dev_type_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, dev_type, dev_type_len); p += dev_type_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;

    /* Property: role = "SEP". */
    memcpy(p, "role", 4); memset(p + 4, 0, 28); p += 32;
    sz = role_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, role, role_len); p += role_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;

    /* Property: interrupt-parent = the gic's phandle, raw. */
    memcpy(p, "interrupt-parent", 16); memset(p + 16, 0, 16); p += 32;
    sz = 4; memcpy(p, &sz, 4); p += 4;
    memcpy(p, gic_ph, 4); p += 4;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;

    /* Property: AAPL,phandle = 0xf0, unique in the tree. */
    memcpy(p, "AAPL,phandle", 12); memset(p + 12, 0, 20); p += 32;
    sz = 4; memcpy(p, &sz, 4); p += 4;
    uint32_t sep_ph = 0xf0; memcpy(p, &sep_ph, 4); p += 4;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;

    /* Child: iop-sep-nub node. */
    uint32_t nub_nprop = 6, nub_nchild = 0;
    memcpy(p, &nub_nprop, 4); p += 4;
    memcpy(p, &nub_nchild, 4); p += 4;
    
    /* Property: name = "iop-sep-nub". */
    memcpy(p, "name", 4); memset(p + 4, 0, 28); p += 32;
    sz = nub_name_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, nub_name, nub_name_len); p += nub_name_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    
    /* Property: compatible = "iop-nub,sep". */
    memcpy(p, "compatible", 10); memset(p + 10, 0, 22); p += 32;
    sz = nub_compat_len; memcpy(p, &sz, 4); p += 4;
    memcpy(p, nub_compat, nub_compat_len); p += nub_compat_len;
    while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;

    /* The tz image sizes (real-hardware values): AppleSEPManager allocates
       its sepOS boot buffers from these. */
    static const struct { const char *name; uint32_t val; } nub_props[4] = {
        {"tz0-size", 0x01db0000u}, {"tz1-size", 0x00800000u},
        {"tz0-size-set", 1}, {"tz1-size-set", 0},
    };
    for (int i = 0; i < 4; i++) {
        uint32_t nl = (uint32_t)strlen(nub_props[i].name);
        memcpy(p, nub_props[i].name, nl);
        memset(p + nl, 0, 32 - nl); p += 32;
        sz = 4; memcpy(p, &sz, 4); p += 4;
        uint32_t v = nub_props[i].val;
        memcpy(p, &v, 4); p += 4;
        while (((uint8_t *)p - sep_buf) & 3) *p++ = 0;
    }
    
    /* Add the SEP node as a child of /arm-io. */
    AdtNode *sep_node = calloc(1, sizeof(AdtNode));
    if (!sep_node) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: out of memory\n");
        free(sep_buf);
        adt_free_node(tree);
        return 0;
    }
    /* Parse the SEP node properly so the nub child is recognized by the serializer. */
    uint64_t sep_parsed = adt_parse_node(sep_buf, sep_node_size, sep_node);
    if (!sep_parsed) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed to parse built node\n");
        free(sep_buf);
        adt_free_node(sep_node); /* not linked into the tree yet */
        adt_free_node(tree);
        return 0;
    }
    /* Verify the parsed node has the expected structure. */
    if (sep_node->nprop != 10 || sep_node->nchild != 1) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: parsed node has %u props, %u children (expected 10, 1)\n",
                sep_node->nprop, sep_node->nchild);
        free(sep_buf);
        adt_free_node(sep_node); /* not linked into the tree yet */
        adt_free_node(tree);
        return 0;
    }
    
    /* Expand /arm-io's children array. */
    AdtNode **new_children = realloc(arm_io->children, (arm_io->nchild + 1) * sizeof(AdtNode *));
    if (!new_children) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: realloc failed\n");
        free(sep_buf);
        adt_free_node(sep_node); /* not linked into the tree yet */
        adt_free_node(tree);
        return 0;
    }
    arm_io->children = new_children;
    arm_io->children[arm_io->nchild] = sep_node;
    arm_io->nchild++;
    
    /* Serialize the tree into a new buffer. */
    uint64_t new_size = avail + sep_node_size + 1024; /* extra space */
    uint8_t *new_tree = calloc(1, new_size);
    if (!new_tree) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: out of memory\n");
        free(sep_buf);
        adt_free_node(tree);
        return 0;
    }
    
    uint64_t written = adt_serialize_node(tree, new_tree, new_tree, new_size);
    if (!written) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed to serialize\n");
        free(new_tree);
        free(sep_buf);
        adt_free_node(tree);
        return 0;
    }
    if (written > room) {
        fprintf(stderr, "hengevm: device tree: SEP injection failed: rebuilt tree (%llu bytes) exceeds room at tree (%llu bytes)\n",
                (unsigned long long)written, (unsigned long long)room);
        free(new_tree);
        free(sep_buf);
        adt_free_node(tree);
        return 0;
    }
    
    /* Replace the old tree with the new one. */
    memcpy(root, new_tree, written);
    uint64_t tail = room - written;
    memset(root + written, 0, tail < 64 ? tail : 64); /* zero a little tail for safety */
    
    fprintf(stderr, "hengevm: device tree: injected SEP node via rebuild (%llu -> %llu bytes)\n",
            (unsigned long long)avail, (unsigned long long)written);

    /* One-shot visibility proof: dump the rebuilt tree's /arm-io children,
       so the field log shows the sep node exactly as the kernel will see it. */
    if (getenv("HV_DT_DUMP_AFTER")) adt_dump_armio(root, written);

    free(new_tree);
    free(sep_buf);
    adt_free_node(tree); /* frees sep_node as a child of arm-io */
    
    return written;
    
    #undef PROP_HDR
    #undef ALIGN4
}

/* Rewrite the held final tree in its own format. */
static int patch_final(void) {
    if (final_adt) {
        int ch = 0;
        adt_walk(ram + final_off, final_len, 0, &ch);
        /* Check for SEP node (needed for AppleSEPKeyStore to probe). */
        uint8_t *arm_io = adt_find_path(ram + final_off, final_len, "/arm-io", NULL);
        if (arm_io) {
            /* Check if /arm-io has a "sep" child. */
            uint32_t nprop = le32(arm_io), nchild = le32(arm_io + 4);
            uint64_t off = 8;
            for (uint32_t i = 0; i < nprop; i++) {
                if (off + 36 > final_len) break;
                uint32_t size = le32(arm_io + off + 32) & 0x7fffffff;
                off += 36;
                if (size > final_len - off) break;
                off += (size + 3) & ~3u;
            }
            int has_sep = 0;
            for (uint32_t i = 0; i < nchild; i++) {
                if (off >= final_len) break;
                uint8_t *child = arm_io + off;
                const char *cname = adt_node_name(child, final_len - off);
                if (cname && !strcmp(cname, "sep")) {
                    has_sep = 1;
                    break;
                }
                int dummy = 0;
                uint64_t child_size = adt_walk(child, final_len - off, 0, &dummy);
                if (!child_size) break;
                off += child_size;
            }
            if (!has_sep && getenv("HV_SEP")) {
                if (!ba_len_slot) {
                    fprintf(stderr, "hengevm: device tree: /arm-io has no sep node; skipping injection "
                            "(boot_args length slot unknown — tree was found by scan, not by boot_args; "
                            "a rebuilt tree could be truncated by the kernel)\n");
                } else {
                    fprintf(stderr, "hengevm: device tree: /arm-io has no sep node; attempting injection (rebuild)\n");
                    /* Inject the SEP node via tree rebuild. VMAPPLE_SEP = 0x30250000, HV_SEP_BYTES = 0x9000.
                       IRQs: VMAPPLE_IRQ_SEP = 0x13 (SPI numbers, not INTIDs). */
                    uint64_t written = adt_inject_sep_rebuild(ram + final_off, final_len,
                                                              ram_size - final_off,
                                                              0x30250000ull, 0x9000, 0x13);
                    if (written) {
                        final_len = written;
                        /* Tell boot_args the tree grew, or the kernel reads a truncated tree. */
                        uint64_t nl = written;
                        memcpy(ba_len_slot, &nl, 8);
                        fprintf(stderr, "hengevm: device tree: SEP node injected; boot_args tree length now %llu bytes; re-walking to apply patches\n",
                                (unsigned long long)written);
                        int dummy = 0;
                        adt_walk(ram + final_off, final_len, 0, &dummy);
                    }
                }
            }
        }
        return ch;
    }
    return hv_dt_fixup_blob(ram + final_off, final_len);
}

int hv_dt_fixup_tree(uint64_t offset, uint64_t len) {
    if (!active || have_final) return have_final;
    if (offset + 40 > ram_size || len < 40 || len > (1u << 20) || offset + len > ram_size) return 0;
    uint8_t *b = ram + offset;
    int adt = 0, n = 0;
    if (is_dtb(b, len)) {
        n = hv_dt_fixup_blob(b, len);
    } else {
        int ch = 0;
        if (!adt_walk(b, len, 0, &ch)) return 0; /* neither an FDT blob nor an ADT */
        adt = 1;
        n = ch;
    }
    have_final = 1;
    final_off = offset;
    final_len = len;
    final_adt = adt;
    fprintf(stderr, "hengevm: device tree: holding the final tree at RAM +%llx (%llu bytes, %s)\n",
            (unsigned long long)offset, (unsigned long long)len, adt ? "Apple ADT" : "FDT");
    if (n) {
        fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                (unsigned long long)offset, n, n == 1 ? "" : "s");
        total_changed += n;
    }
    if (adt && !dt_dumped) { /* once per boot, before any SEP injection edits the tree */
        dt_dumped = 1;
        adt_dump_armio(b, len);
    }
    return 1;
}

/* Patch a tree found by the scan, remembering it so a value iBoot puts back is
   replaced again. */
static void consider(uint64_t off, uint64_t avail) {
    if (!is_dtb(ram + off, avail)) return;
    int known = 0;
    for (int i = 0; i < ntracked; i++) known |= tracked[i] == off;
    if (!known && ntracked < 8) tracked[ntracked++] = off;
    int n = hv_dt_fixup_blob(ram + off, avail);
    if (n) {
        fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d identity string%s\n",
                (unsigned long long)off, n, n == 1 ? "" : "s");
        total_changed += n;
    }
}

/* boot_args names the final tree's exact address: DeviceTreeP at +96 (q[12]),
   length at +104 (q[13]); try +88 (q[11]) too in case this revision has no
   machineType. DeviceTreeP is a kASLR-slid VIRTUAL address (0xfffffe…): physical
   is vaddr - virt_base + phys_base, as m1n1's boot protocol documents. The magic
   check decides which candidate is right. */
static uint64_t dt_phys(uint64_t v, uint64_t virt_base, uint64_t phys_base) {
    if (v >> 40 == 0xfffffe && virt_base) return v - virt_base + phys_base;
    return v; /* already physical */
}

/* A quick gate before the full parse: an FDT magic, or an ADT root with sane
   nonzero counts. Keeps the walker off obvious garbage. */
static int looks_like_tree(const uint8_t *b, uint64_t avail) {
    if (avail < 40) return 0;
    if (be32(b) == 0xd00dfeed) return 1;
    uint32_t nprop = le32(b), nchild = le32(b + 4);
    return nprop > 0 && nprop <= 4096 && nchild <= 4096;
}

static void find_boot_args_tree(void) {
    if (have_final) return;
    for (uint64_t off = 0; off + 0x1000 <= ram_size; off += 0x4000) {
        const uint64_t *q = (const uint64_t *)(ram + off);
        const uint16_t *h = (const uint16_t *)(ram + off);
        if (h[0] < 2 || h[0] > 3 || h[1] < 1 || h[1] > 3) continue; /* revision, version */
        if (q[1] >> 40 != 0xfffffe || q[2] < ram_base || q[2] >= ram_base + ram_size || q[3] == 0 || q[3] > ram_size)
            continue;
        if (ba_logged < 3) {
            ba_logged++;
            uint64_t pa = dt_phys(q[12], q[1], q[2]);
            fprintf(stderr, "hengevm: device tree: boot_args at RAM +%llx: virt_base=%llx phys_base=%llx devtree=%llx -> phys %llx, len %u\n",
                    (unsigned long long)off, (unsigned long long)q[1], (unsigned long long)q[2],
                    (unsigned long long)q[12], (unsigned long long)pa, (uint32_t)q[13]);
            if (pa >= ram_base && pa - ram_base + 16 <= ram_size) {
                const uint8_t *d = ram + (pa - ram_base);
                fprintf(stderr, "hengevm: device tree:   bytes at the tree: %02x %02x %02x %02x %02x %02x %02x %02x\n",
                        d[0], d[1], d[2], d[3], d[4], d[5], d[6], d[7]);
            }
        }
        const uint64_t cand[2] = {q[12], q[11]};
        const uint32_t clen[2] = {(uint32_t)q[13], (uint32_t)q[12]};
        for (int c = 0; c < 2; c++) {
            uint64_t dt_pa = dt_phys(cand[c], q[1], q[2]);
            uint32_t dt_len = clen[c];
            if (dt_pa < ram_base || dt_pa - ram_base + 40 > ram_size || dt_len < 40 || dt_len > (1u << 20) ||
                dt_pa - ram_base + dt_len > ram_size) continue;
            uint64_t dt_off = dt_pa - ram_base;
            if (looks_like_tree(ram + dt_off, dt_len) && hv_dt_fixup_tree(dt_off, dt_len)) {
                /* Remember which boot_args q-word holds the tree's length so a
                   later rebuild (e.g. SEP node injection) can update it too.
                   c==0: tree ptr q[12], len q[13]; c==1: tree ptr q[11], len q[12]. */
                ba_len_slot = ram + off + (c == 0 ? 104 : 96);
                return;
            }
        }
    }
}

/* The surest anchor: the product-name string the kernel displays. boot_args may
   point at a wrapped tree, and the magic may sit at any alignment, so find the
   string itself, then the tree header before it. If the tree parses, both strings
   are rewritten through it; if its format is opaque, the display string is patched
   in place (safe for product-name; the model identifier is left to a real tree). */
static void patch_name_in_place(uint64_t off) {
    uint32_t sl = (uint32_t)strlen(STOCK_NAME) + 1, n = (uint32_t)strlen(want_name) + 1;
    if (!want_name[0] || n > sl || memcmp(ram + off, STOCK_NAME, sl)) return;
    memcpy(ram + off, want_name, n);
    memset(ram + off + n, 0, sl - n);
    total_changed++;
    fprintf(stderr, "hengevm: device tree: patched product-name in place at RAM +%llx\n", (unsigned long long)off);
}

static void find_by_string(void) {
    if (have_final) return;
    size_t nlen = strlen(STOCK_NAME) + 1; /* the property value, NUL included */
    uint64_t pos = 0;
    int hits = 0;
    while (pos + nlen <= ram_size) {
        const uint8_t *hit = memmem(ram + pos, ram_size - pos, STOCK_NAME, nlen);
        if (!hit) break;
        uint64_t hoff = (uint64_t)(hit - ram);
        string_hits++;
        if (hits < 3)
            fprintf(stderr, "hengevm: device tree: product-name string at RAM +%llx\n", (unsigned long long)hoff);
        hits++;
        /* The tree's magic precedes the string; walk back to the nearest valid
           header whose span reaches the string. */
        uint64_t floor = hoff > (1u << 20) ? hoff - (1u << 20) : 0;
        int found = 0;
        for (uint64_t b = hoff & ~3ull; b > floor; b -= 4) {
            const uint8_t *c = ram + b;
            if (c[0] != 0xd0 || c[1] != 0x0d || c[2] != 0xfe || c[3] != 0xed) continue;
            if (!is_dtb(c, ram_size - b) || b + be32(c + 4) <= hoff) continue;
            fprintf(stderr, "hengevm: device tree: the string sits in a tree at RAM +%llx (%u bytes)\n",
                    (unsigned long long)b, be32(c + 4));
            hv_dt_fixup_tree(b, be32(c + 4));
            found = 1;
            break;
        }
        if (found) return;
        if (hits <= 3)
            fprintf(stderr, "hengevm: device tree: no tree magic before the string at +%llx; patching the string\n",
                    (unsigned long long)hoff);
        patch_name_in_place(hoff);
        pos = hoff + nlen;
    }
}

/* One scan pass. Runs on the background thread (or, in tests, inline). */
static void scan_pass(void) {
    passes++;
    /* Trees already found may have had a value put back. */
    for (int i = 0; i < ntracked; i++) {
        if (tracked[i] + 40 > ram_size || !is_dtb(ram + tracked[i], ram_size - tracked[i])) continue;
        int n = hv_dt_fixup_blob(ram + tracked[i], ram_size - tracked[i]);
        if (n) {
            fprintf(stderr, "hengevm: device tree at RAM +%llx: rewrote %d string%s again\n",
                    (unsigned long long)tracked[i], n, n == 1 ? "" : "s");
            total_changed += n;
        }
    }
    /* Page-aligned trees anywhere in RAM: iBoot may load the tree high. */
    for (uint64_t off = 0; off + 40 <= ram_size; off += 0x1000) {
        const uint8_t *b = ram + off;
        if (b[0] != 0xd0 || b[1] != 0x0d || b[2] != 0xfe || b[3] != 0xed) continue;
        magic_seen++;
        if (!is_dtb(b, ram_size - off)) {
            if (magic_logged < 5) {
                magic_logged++;
                fprintf(stderr, "hengevm: device tree: magic at RAM +%llx, header rejected (ver %u, total %u, struct@%u, strings@%u)\n",
                        (unsigned long long)off, be32(b + 20), be32(b + 4), be32(b + 8), be32(b + 12));
            }
            continue;
        }
        magic_valid++;
        consider(off, ram_size - off);
    }
    /* Finer: iBoot's heap allocations are 16-byte aligned, not always page-aligned. */
    uint64_t limit = ram_size < SCAN_WINDOW ? ram_size : SCAN_WINDOW;
    for (uint64_t off = 0; off + 40 <= limit; off += 16) {
        const uint8_t *b = ram + off;
        if (b[0] == 0xd0 && b[1] == 0x0d && b[2] == 0xfe && b[3] == 0xed) consider(off, limit - off);
    }
    find_boot_args_tree();
    find_by_string();
}

void hv_dt_fixup_poll(void) {
    if (!active) return;
    double t = now();
    if (t - started > GIVE_UP) {
        fprintf(stderr, "hengevm: device tree: giving up after %.0f s (%d rewritten)\n", GIVE_UP, total_changed);
        active = 0;
        return;
    }
    /* The final tree, once boot_args has named it: re-patch at once, no throttle. */
    if (have_final) {
        int n = patch_final();
        if (n) {
            fprintf(stderr, "hengevm: device tree (final) at RAM +%llx: rewrote %d string%s\n",
                    (unsigned long long)final_off, n, n == 1 ? "" : "s");
            total_changed += n;
        }
        return;
    }
    if (t - last_pass < SCAN_EVERY) return;
    last_pass = t;
    scan_pass();
}

static void *scan_thread(void *arg) {
    (void)arg;
    while (atomic_load(&active)) {
        hv_dt_fixup_poll();
        usleep(1000);
    }
    atomic_store(&scan_busy, 0);
    return NULL;
}

/* Wait until no scan thread is reading ram any more. */
static void wait_thread_done(void) {
    while (atomic_load(&scan_busy)) usleep(1000);
}

void hv_dt_fixup_run(void) {
    wait_thread_done(); /* a previous thread may still be draining from an earlier boot */
    pthread_t t;
    atomic_store(&scan_busy, 1); /* before create: the thread may finish before we look */
    if (pthread_create(&t, NULL, scan_thread, NULL) != 0) atomic_store(&scan_busy, 0);
    else pthread_detach(t);
}

void hv_dt_fixup_stop(void) {
    int was_active = atomic_exchange(&active, 0);
    wait_thread_done();
    if (!was_active) return;
    fprintf(stderr, "hengevm: device tree: the GPU drew after %llu passes (%llu tree magic seen, %llu valid, %llu name strings); %d string%s rewritten%s\n",
            (unsigned long long)passes, (unsigned long long)magic_seen, (unsigned long long)magic_valid,
            (unsigned long long)string_hits, total_changed, total_changed == 1 ? "" : "s",
            total_changed ? "" : ", the guest keeps its own name");
}