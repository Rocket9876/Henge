/* host/dt_fixup.c: the identity rewrite, on crafted device trees. The blob
   builder lays out a v17 tree the way the firmware's comes: root `model`,
   /product/product-name, and neighbours that must not move. */
#include "dt_fixup.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures;
#define CHECK(cond) do { if (!(cond)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); failures++; } } while (0)

static uint8_t blob[8192];
static uint32_t spos, stroff, strpos, last_len_off, last_vmm_len_off;

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}
/* The firmware plants little-endian ints (vmm-present = 1), and the ADT writer
   below is little-endian too. */
static uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void b_reset(void) {
    memset(blob, 0, sizeof blob);
    spos = 40 + 16; /* header, then one empty reservation entry */
    stroff = 4096;
    strpos = 0;
}
static void b_begin(const char *name) {
    put32(blob + spos, 1);
    spos += 4;
    uint32_t n = (uint32_t)strlen(name) + 1;
    memcpy(blob + spos, name, n);
    spos += (n + 3) & ~3u;
}
static void b_end(void) {
    put32(blob + spos, 2);
    spos += 4;
}
static void b_prop_slot(const char *name, const char *value, uint32_t slot) {
    uint32_t nameoff = strpos, nn = (uint32_t)strlen(name) + 1;
    memcpy(blob + stroff + strpos, name, nn);
    strpos += nn;
    uint32_t vn = (uint32_t)strlen(value) + 1;
    last_len_off = spos + 4;
    put32(blob + spos, 3);
    put32(blob + spos + 4, slot);
    put32(blob + spos + 8, nameoff);
    memcpy(blob + spos + 12, value, vn);
    memset(blob + spos + 12 + vn, 0, slot - vn);
    spos += 12 + ((slot + 3) & ~3u);
}
static void b_prop(const char *name, const char *value) {
    b_prop_slot(name, value, (uint32_t)strlen(value) + 1);
}
/* An integer property: a big-endian u32 value, like the firmware's vmm-present.
   last_len_off points at its length field, so a test can check it never moves. */
static void b_prop_u32(const char *name, uint32_t value) {
    uint32_t nameoff = strpos, nn = (uint32_t)strlen(name) + 1;
    memcpy(blob + stroff + strpos, name, nn);
    strpos += nn;
    last_len_off = spos + 4;
    put32(blob + spos, 3);          /* FDT_PROP */
    put32(blob + spos + 4, 4);      /* len = 4 */
    put32(blob + spos + 8, nameoff);
    put32(blob + spos + 12, value); /* big-endian value */
    spos += 16;
}
static void b_finish(void) {
    put32(blob + spos, 9);
    spos += 4;
    put32(blob + 0, 0xd00dfeed);
    put32(blob + 4, stroff + strpos); /* the strings block sits past the struct, inside totalsize */
    put32(blob + 8, 40 + 16);
    put32(blob + 12, stroff);
    put32(blob + 16, 40);
    put32(blob + 20, 17);
    put32(blob + 24, 16);
    put32(blob + 28, 0);
    put32(blob + 32, strpos);
    put32(blob + 36, spos - (40 + 16));
}
/* The firmware's tree, as far as identity goes. name_off receives the offset of
   product-name's length field, so the test can check it never moves. */
static void b_vmapple(const char *product_name, uint32_t *name_len_off) {
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_prop("compatible", "VMA2MACOSAP");
    b_prop_u32("vmm-present", 1); /* the VM marker the guest kernel reads (XNU IODTGetDefault) */
    last_vmm_len_off = last_len_off;
    b_begin("product");
    b_prop("product-name", product_name);
    if (name_len_off) *name_len_off = last_len_off;
    b_prop("product-soc-name", "Apple M1 (Virtual)");
    b_prop("product-description", "virtual machine for ARM-v8.4 with Apple Silicon extensions");
    b_end();
    b_begin("chosen");
    b_prop("boot-args", "");
    b_end();
    b_end();
    b_finish();
}

static void test_both(void) {
    uint32_t len_off = 0;
    b_vmapple("Apple Virtual Machine 1", &len_off);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1", NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 3); /* model + product-name + the vmm tell */
    CHECK(memcmp(blob + len_off + 8, "iPhone 17 Pro\0", 14) == 0);
    CHECK(get32(blob + len_off) == 24);                    /* the property keeps its length */
    for (uint32_t i = 14; i < 24; i++) CHECK(blob[len_off + 8 + i] == 0); /* NUL-padded */
    CHECK(!memmem(blob, get32(blob + 4), "Apple Virtual Machine 1", 24));
    CHECK(!memmem(blob, get32(blob + 4), "VirtualMac2,1", 12));
    CHECK(memmem(blob, get32(blob + 4), "iPhone18,1", 10));
    CHECK(memmem(blob, get32(blob + 4), "Apple M1 (Virtual)", 17)); /* the chip is the cfg region's business */
    CHECK(get32(blob + last_vmm_len_off) == 4);          /* vmm-present keeps its length */
    CHECK(get32(blob + last_vmm_len_off + 8) == 0);      /* ...and its value is zeroed */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* a second pass changes nothing */
}

static void test_name_only(void) {
    b_vmapple("Apple Virtual Machine 1", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 2); /* product-name + the vmm tell */
    CHECK(memmem(blob, get32(blob + 4), "VirtualMac2,1", 12));
}

/* The chip name: "Apple M1 (Virtual)" is the About window's "Unknown Chip" and
   a VM tell of its own, so a requested chip name replaces it. Without one the
   stock value stays (the config region's business). */
static void test_soc_name(void) {
    b_vmapple("Apple Virtual Machine 1", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, NULL, NULL, "Apple M1") == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 2); /* product-soc-name + the vmm tell */
    CHECK(!memmem(blob, get32(blob + 4), "Apple M1 (Virtual)", 17));
    CHECK(memmem(blob, get32(blob + 4), "Apple M1\0", 9));
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0); /* a second pass changes nothing */
}

static void test_too_long(void) {
    uint32_t len_off = 0;
    b_vmapple("Apple Virtual Machine 1", &len_off);
    /* The vmm-present watch is active even when the name does not fit. */
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "A name far too long for the slot", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1); /* the name does not fit; only the vmm tell goes */
    CHECK(memcmp(blob + len_off + 8, "Apple Virtual Machine 1", 24) == 0);
}

/* A raw property value, for the binary vmm-present the firmware plants. */
static void b_prop_raw(const char *name, const uint8_t *value, uint32_t len) {
    uint32_t nameoff = strpos, nn = (uint32_t)strlen(name) + 1;
    memcpy(blob + stroff + strpos, name, nn);
    strpos += nn;
    put32(blob + spos, 3);
    put32(blob + spos + 4, len);
    put32(blob + spos + 8, nameoff);
    memcpy(blob + spos + 12, value, len);
    spos += 12 + ((len + 3) & ~3u);
}

/* The VM tell: hvg_sysctl.c answers kern.hv_vmm_present from IODTGetDefault
   ("vmm-present"), so a planted 1 sends user space down the attestation path.
   Zeroing the value makes the guest answer like bare metal. */
static void test_vmm_present(void) {
    b_reset();
    b_begin("");
    const uint8_t one[4] = {1, 0, 0, 0};
    uint32_t value_off = spos + 12; /* the property header is 12 bytes */
    b_prop_raw("vmm-present", one, 4);
    b_prop("model", "VirtualMac2,1");
    b_end();
    b_finish();
    CHECK(le32(blob + value_off) == 1); /* planted, before the patch */
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, NULL, NULL, NULL) == 1); /* the watch alone is enough */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1);
    CHECK(le32(blob + value_off) == 0);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0); /* idempotent */
}

static void test_other_tree(void) {
    b_vmapple("Some Other Machine", NULL);
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1", NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 2); /* the model is stock and the vmm tell goes; the name is not ours to touch */
    CHECK(memmem(blob, get32(blob + 4), "Some Other Machine", 19));
}

static void test_garbage(void) {
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", "iPhone18,1", NULL) == 1);
    b_reset();
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* all zero */
    CHECK(hv_dt_fixup_blob(blob, 10) == 0);                /* truncated header */
    b_vmapple("Apple Virtual Machine 1", NULL);
    CHECK(hv_dt_fixup_blob(blob, 40) == 0);                /* header only */
    put32(blob + 4, 0xffffffff);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* totalsize lies */
    b_vmapple("Apple Virtual Machine 1", NULL);
    put32(blob + 8, 0xffff0000);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);       /* struct offset lies */
    b_vmapple("Apple Virtual Machine 1", NULL);
    put32(blob + (40 + 16) + 4 + 4 + 4, 0xffffff00);         /* first property's length lies (BEGIN_NODE, name "", PROP) */
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 0);
}

static void test_scan(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    memcpy(ram + 0x10000, blob, get32(blob + 4));
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1", NULL) == 1);
    hv_dt_fixup_poll(); /* the first pass scans at once */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    hv_dt_fixup_poll(); /* throttled: a no-op, and safe */
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL) == 1); /* the watch alone keeps it active */
    hv_dt_fixup_poll();
    free(ram);
}

static void test_oversized_slot(void) {
    b_reset();
    b_begin("");
    b_prop("model", "VirtualMac2,1");
    b_begin("product");
    b_prop_slot("product-name", "Apple Virtual Machine 1", 64); /* a fixed-size slot, NUL-padded */
    uint32_t len_off = last_len_off;
    b_end();
    b_end();
    b_finish();
    CHECK(hv_dt_fixup_start(blob, sizeof blob, 0, "iPhone 17 Pro", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_blob(blob, sizeof blob) == 1);
    CHECK(get32(blob + len_off) == 64); /* the slot keeps its size */
    CHECK(memcmp(blob + len_off + 8, "iPhone 17 Pro\0", 14) == 0);
    for (uint32_t i = 14; i < 64; i++) CHECK(blob[len_off + 8 + i] == 0);
}

static void test_final_tree(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    uint32_t total = get32(blob + 4);
    memcpy(ram + 0x8000, blob, total);
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0x8000, total) == 1); /* boot_args named it */
    CHECK(hv_dt_fixup_tree(0, 0) == 1);          /* already held */
    hv_dt_fixup_poll();                          /* patches the final tree at once, no throttle */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    hv_dt_fixup_stop();
    hv_dt_fixup_poll();                          /* inactive: safe */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0x9000, 100) == 0);   /* no tree at that address */
    free(ram);
}

static void test_string_fallback(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    memcpy(ram + 0x50000, "Apple Virtual Machine 1\0", 24); /* the string, but no tree magic anywhere */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", NULL, NULL) == 1);
    hv_dt_fixup_poll();
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(!memmem(ram, size, "Apple Virtual Machine 1", 24));
    free(ram);
}

static void test_string_tree(void) {
    uint64_t size = 2 << 20;
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    b_vmapple("Apple Virtual Machine 1", NULL);
    uint32_t total = get32(blob + 4);
    memcpy(ram + 0x10004, blob, total); /* 4-byte aligned: neither the page nor the 16-byte scan sees it */
    CHECK(hv_dt_fixup_start(ram, size, 0, "iPhone 17 Pro", "iPhone18,1", NULL) == 1);
    hv_dt_fixup_poll(); /* the string anchor walks back to the magic and patches */
    CHECK(memmem(ram, size, "iPhone 17 Pro", 13));
    CHECK(memmem(ram, size, "iPhone18,1", 10));
    free(ram);
}

/* Apple's ADT: nodes of {u32 prop_count, u32 child_count}, properties of
   {char name[32], u32 size, value}. No magic. (m1n1 adt.py.) */
static uint8_t adt[8192];
static uint32_t apos;
static uint32_t vmm_off; /* offset of the planted vmm-present value, for exact checks */
static void a_u32(uint32_t v) {
    adt[apos] = (uint8_t)v;
    adt[apos + 1] = (uint8_t)(v >> 8);
    adt[apos + 2] = (uint8_t)(v >> 16);
    adt[apos + 3] = (uint8_t)(v >> 24);
    apos += 4;
}
static void a_prop(const char *name, const char *value, uint32_t size) {
    memset(adt + apos, 0, 32);
    memcpy(adt + apos, name, strlen(name));
    apos += 32;
    a_u32(size);
    memcpy(adt + apos, value, size);
    apos += (size + 3) & ~3u;
}
static uint32_t adt_vmm_val_off;
static void build_adt(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(3); /* root: three properties */
    a_u32(1); /* one child */
    a_prop("model", "VirtualMac2,1\0", 14);
    a_prop("compatible", "VirtualMac2,1\0AppleVirtualPlatformARM\0", 38); /* must NOT change */
    vmm_off = apos + 36; /* name[32] + size, then the value */
    adt_vmm_val_off = vmm_off;
    a_prop("vmm-present", "\x01\x00\x00\x00", 4); /* the VM tell: must go to zero */
    a_u32(1); /* product child: one property */
    a_u32(0);
    a_prop("product-name", "Apple Virtual Machine 1\0", 24);
}

static void test_adt(void) {
    build_adt();
    /* Exact offsets: a whole-buffer search would also hit the child counts,
       which are 1 too. */
    CHECK(le32(adt + vmm_off) == 1); /* planted, before the patch */
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iPhone 18 Pro Max", "iPhone19,7", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1); /* parses as an ADT, patches at once */
    CHECK(le32(adt + vmm_off) == 0); /* the VM tell is gone */
    CHECK(memmem(adt, apos, "iPhone19,7", 10));            /* model rewritten */
    CHECK(memmem(adt, apos, "iPhone 18 Pro Max", 17));     /* product-name rewritten */
    CHECK(!memmem(adt, apos, "Apple Virtual Machine 1", 23));
    CHECK(memmem(adt, apos, "VirtualMac2,1", 13));         /* compatible keeps it: driver matching safe */
    CHECK(memmem(adt, apos, "AppleVirtualPlatformARM", 23));
    CHECK(adt[adt_vmm_val_off] == 0 && adt[adt_vmm_val_off + 1] == 0 &&
          adt[adt_vmm_val_off + 2] == 0 && adt[adt_vmm_val_off + 3] == 0); /* vmm-present zeroed */
    int again = 0;
    CHECK(hv_dt_fixup_tree(0, apos) == 1);                 /* already held */
    (void)again;
}

static void test_vm_strings(void) {
    apos = 0;
    memset(adt, 0, sizeof adt);
    a_u32(4); /* root: four properties */
    a_u32(0);
    a_prop("sub-product-type", "VirtualMac2,1\0", 14);
    a_prop("model-number", "VM001D/A\0\0\0\0\0\0\0\0", 16);
    a_prop("product-description", "virtual machine for ARM-v8.4 with Apple Silicon extensions\0", 60);
    a_prop("target-sub-type", "VMA2MACOSAP\0", 11);
    CHECK(hv_dt_fixup_start(adt, sizeof adt, 0, "iMac", "iMac21,1", NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, apos) == 1);
    CHECK(!memmem(adt, apos, "VirtualMac2,1", 13));
    CHECK(memmem(adt, apos, "iMac21,1", 8));
    CHECK(!memmem(adt, apos, "VM001D/A", 8));
    CHECK(memmem(adt, apos, "M1R33ZD/A", 9));
    CHECK(!memmem(adt, apos, "virtual machine", 15));
    CHECK(memmem(adt, apos, "iMac (24-inch, M1, 2021)", 24));
    CHECK(!memmem(adt, apos, "VMA2MACOSAP", 10));
}

/* SEP node injection: the full path — a synthetic boot_args names an ADT with
   an /arm-io node, HV_SEP=1, and the rebuild injects /arm-io/sep and updates
   the boot_args tree length so the kernel does not read a truncated tree. */
static void s_le64(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void s_setenv(const char *name, const char *val) {
#ifdef _WIN32
    if (!val) _putenv(name);
    else { char buf[64]; snprintf(buf, sizeof buf, "%s=%s", name, val); _putenv(buf); }
#else
    if (!val) unsetenv(name);
    else setenv(name, val, 1);
#endif
}
/* Builds a minimal ADT (root -> arm-io -> console) at ram+tree_off, a synthetic
   boot_args at ram+ba_off naming it, and returns the tree's length. */
static uint64_t build_sep_test_env(uint8_t *ram, uint64_t size, uint64_t tree_off, uint64_t ba_off) {
    uint8_t *t = ram + tree_off;
    uint32_t o = 0;
    #define SPROP(dst, off, nm, val, vl) do { \
        memset((dst) + (off), 0, 32); memcpy((dst) + (off), nm, strlen(nm)); \
        (off) += 32; \
        uint32_t _s = (vl); memcpy((dst) + (off), &_s, 4); (off) += 4; \
        memcpy((dst) + (off), val, (vl)); (off) += ((vl) + 3) & ~3u; \
    } while (0)
    /* root: 1 prop, 1 child */
    uint32_t one = 1;
    memcpy(t, &one, 4); memcpy(t + 4, &one, 4); o = 8;
    SPROP(t, o, "name", "root\0", 5);
    /* arm-io: 1 prop, 1 child */
    memcpy(t + o, &one, 4); memcpy(t + o + 4, &one, 4); o += 8;
    SPROP(t, o, "name", "arm-io\0", 7);
    /* console: 1 prop, no children */
    uint32_t zero = 0;
    memcpy(t + o, &one, 4); memcpy(t + o + 4, &zero, 4); o += 8;
    SPROP(t, o, "name", "console\0", 8);
    uint64_t len = o;
    /* boot_args: revision 2, version 1, virt/phys bases, tree ptr + len */
    uint8_t *ba = ram + ba_off;
    ba[0] = 2; ba[1] = 0; /* revision */
    ba[2] = 1; ba[3] = 0; /* version */
    s_le64(ba + 8, 0xfffffe0000000000ull);  /* q[1] virt_base */
    s_le64(ba + 16, 0);                     /* q[2] phys_base */
    s_le64(ba + 24, 0x1000);                /* q[3] size */
    s_le64(ba + 96, 0xfffffe0000008000ull); /* q[12] tree vaddr = virt_base + 0x8000 */
    s_le64(ba + 104, len);                  /* q[13] tree length */
    #undef SPROP
    (void)size;
    return len;
}

static void test_sep_injection(void) {
    uint64_t size = 2 << 20;
    uint64_t tree_off = 0x8000, ba_off = 0x4000;

    /* Without HV_SEP: no injection. */
    uint8_t *ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    uint64_t len = build_sep_test_env(ram, size, tree_off, ba_off);
    s_setenv("HV_SEP", NULL);
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL) == 1);
    hv_dt_fixup_poll(); /* boot_args names the tree */
    hv_dt_fixup_poll(); /* would inject if HV_SEP were set */
    CHECK(!memmem(ram, size, "iop-sep,ascwrap-v4", 18));
    uint64_t slot = 0;
    for (int i = 0; i < 8; i++) slot |= (uint64_t)ram[ba_off + 104 + i] << (8 * i);
    CHECK(slot == len); /* untouched */
    hv_dt_fixup_stop();
    free(ram);

    /* With HV_SEP=1: injection happens, boot_args length is updated. */
    ram = calloc(1, size);
    CHECK(ram != NULL);
    if (!ram) return;
    len = build_sep_test_env(ram, size, tree_off, ba_off);
    s_setenv("HV_SEP", "1");
    CHECK(hv_dt_fixup_start(ram, size, 0, NULL, NULL, NULL) == 1);
    hv_dt_fixup_poll();
    hv_dt_fixup_poll(); /* patch_final: injection via rebuild */
    CHECK(memmem(ram + tree_off, size - tree_off, "iop-sep,ascwrap-v4", 18));
    CHECK(memmem(ram + tree_off, size - tree_off, "iop-nub,sep", 11));
    CHECK(memmem(ram + tree_off, size - tree_off, "console", 7)); /* the old child survives */
    slot = 0;
    for (int i = 0; i < 8; i++) slot |= (uint64_t)ram[ba_off + 104 + i] << (8 * i);
    CHECK(slot > len);                      /* boot_args now names the bigger tree */
    CHECK(slot < 4096);
    CHECK(memmem(ram + tree_off, slot, "iop-sep,ascwrap-v4", 18)); /* new tree fits the new length */
    hv_dt_fixup_poll(); /* a second patch pass: sep exists now, no further injection */
    CHECK(memmem(ram + tree_off, size - tree_off, "iop-sep,ascwrap-v4", 18));
    hv_dt_fixup_stop();
    s_setenv("HV_SEP", NULL);
    free(ram);
}

/* The one-shot /arm-io dump: a tree with an interrupt controller and a UART,
   the way the firmware's comes. The dump only logs — the tree must come out
   byte-identical — and runs once per boot, not once per pass. */
static uint8_t dumptest[16384];
static uint32_t dump_len, dump_irq_off, dump_parent_off;
static void build_dump_env(void) {
    memset(dumptest, 0, sizeof dumptest);
    uint8_t *t = dumptest;
    uint32_t o = 0;
    #define DPROP(nm, val, vl) do { \
        memset(t + o, 0, 32); memcpy(t + o, nm, strlen(nm)); o += 32; \
        uint32_t _s = (vl); memcpy(t + o, &_s, 4); o += 4; \
        memcpy(t + o, val, (vl)); o += ((vl) + 3) & ~3u; \
    } while (0)
    uint32_t one = 1, zero = 0, two = 2, five = 5;
    /* root: 1 prop (name), 1 child (arm-io) */
    memcpy(t + o, &one, 4); memcpy(t + o + 4, &one, 4); o += 8;
    DPROP("name", "root\0", 5);
    /* arm-io: 2 props (name, interrupt-parent), 2 children (aic, uart0) */
    memcpy(t + o, &two, 4); memcpy(t + o + 4, &two, 4); o += 8;
    DPROP("name", "arm-io\0", 7);
    uint32_t parent = 0x14;
    dump_parent_off = o + 36; /* interrupt-parent's value lands here */
    DPROP("interrupt-parent", (const char *)&parent, 4);
    /* aic: 2 props, 0 children */
    memcpy(t + o, &two, 4); memcpy(t + o + 4, &zero, 4); o += 8;
    DPROP("name", "aic\0", 4);
    DPROP("compatible", "apple,t8103-aic\0", 16);
    /* uart0: 5 props, 0 children — the encoding under test */
    memcpy(t + o, &five, 4); memcpy(t + o + 4, &zero, 4); o += 8;
    DPROP("name", "uart0\0", 6);
    DPROP("compatible", "uart-1,samsung\0", 15);
    dump_irq_off = o + 36; /* interrupts' value lands here */
    uint32_t irq = 1;
    DPROP("interrupts", (const char *)&irq, 4);
    DPROP("interrupt-parent", (const char *)&parent, 4);
    DPROP("device_type", "uart\0", 5);
    dump_len = o;
    #undef DPROP
}

static void test_dt_dump(void) {
    build_dump_env();
    uint8_t snapshot[sizeof dumptest];
    memcpy(snapshot, dumptest, dump_len);
    CHECK(hv_dt_fixup_start(dumptest, sizeof dumptest, 0, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_dump_count() == -1);           /* not run yet */
    CHECK(hv_dt_fixup_tree(0, dump_len) == 1); /* the dump runs here, once */
    CHECK(hv_dt_dump_count() == 2);            /* aic and uart0 both reached */
    CHECK(memcmp(dumptest, snapshot, dump_len) == 0); /* the dump only logs */
    CHECK(le32(dumptest + dump_irq_off) == 1);        /* uart0's number survives */
    CHECK(le32(dumptest + dump_parent_off) == 0x14);  /* ...and its parent */
    CHECK(hv_dt_fixup_tree(0, dump_len) == 1);        /* already held: no second dump */
    hv_dt_fixup_stop();
    CHECK(hv_dt_fixup_start(dumptest, sizeof dumptest, 0, NULL, NULL, NULL) == 1);
    CHECK(hv_dt_fixup_tree(0, dump_len) == 1);        /* a new boot dumps again */
    CHECK(hv_dt_dump_count() == 2);
    CHECK(memcmp(dumptest, snapshot, dump_len) == 0);
    hv_dt_fixup_stop();
}

int main(void) {
    test_both();
    test_soc_name();
    test_name_only();
    test_too_long();
    test_other_tree();
    test_garbage();
    test_scan();
    test_oversized_slot();
    test_final_tree();
    test_string_fallback();
    test_string_tree();
    test_adt();
    test_vmm_present();
    test_vm_strings();
    test_sep_injection();
    test_dt_dump();
    if (failures) fprintf(stderr, "test_dt_fixup: %d failure%s\n", failures, failures == 1 ? "" : "s");
    else printf("test_dt_fixup: all pass\n");
    return failures ? 1 : 0;
}