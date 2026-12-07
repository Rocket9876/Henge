#include "sep.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* The ASC wrapper (`iop,ascwrap-v4`). Off unless HV_SEP is set. The register
   model follows Stela's stela-soc/src/asc.rs, which follows Linux's
   rtkit-helper.c and apple-mailbox.c and the 26A434 AppleASCWrapV4 kext:
     +0x44   CPU_CONTROL: bit 4 RUN, bit 5 HELD (cleared with RUN on stop)
     +0x80   IDLE_STATUS: (v & 3) != 0 means idle (kext _isIdle)
     +0x8110 A2I_CONTROL: bit 0 enable (held), bit 16 FULL, bit 17 EMPTY
     +0x8114 I2A_CONTROL: bit 0 outbox enable, bits 23:20 waiting count
     +0x8800 A2I_SEND0 (payload), +0x8808 A2I_SEND1 (endpoint; store commits)
     +0x8830 I2A_RECV0 (peek), +0x8838 I2A_RECV1 (pop; endpoint low byte,
             pre-pop count snapshot in bits 55:52)
   A message is two 64-bit words: the payload and the endpoint in the low byte
   of the second. The four ADT interrupt lines, in order: inbox not empty,
   inbox empty, outbox not empty, outbox empty; all levels. AppleA7IOP takes
   index 1 as inbox empty and index 2 as outbox not empty. */

#define CPU_CONTROL 0x44
#define RUN (1ull << 4)
#define CPU_CONTROL_HELD (1ull << 5)
#define IDLE_STATUS 0x80
#define A2I_CONTROL 0x8110
#define I2A_CONTROL 0x8114
#define A2I_SEND0 0x8800
#define A2I_SEND1 0x8808
#define I2A_RECV0 0x8830
#define I2A_RECV1 0x8838
#define CONTROL_ENABLE (1ull)
#define CONTROL_FULL (1ull << 16)
#define CONTROL_EMPTY (1ull << 17)
#define CONTROL_STATUS (CONTROL_FULL | CONTROL_EMPTY | (0xfull << 20))
#define OCCUPANCY_MAX 15

/* SEP frame (payload of an endpoint-0 message; AppleSEPManager::_sendMessageGated):
   service | tag<<8 | opcode<<16 | parameter<<24 | data<<32. */
typedef struct {
    uint8_t service, tag, opcode, parameter;
    uint32_t data;
} HvSepFrame;

static HvSepFrame frame_from(uint64_t payload) {
    HvSepFrame f = {(uint8_t)payload, (uint8_t)(payload >> 8), (uint8_t)(payload >> 16), (uint8_t)(payload >> 24),
                    (uint32_t)(payload >> 32)};
    return f;
}

static uint64_t frame_to(HvSepFrame f) {
    return (uint64_t)f.service | (uint64_t)f.tag << 8 | (uint64_t)f.opcode << 16 | (uint64_t)f.parameter << 24 |
           (uint64_t)f.data << 32;
}

/* ROM opcodes (AppleSEPBooter::bootSEP, _bootAction, generateROMNonce). */
enum {
    ROM_PING = 1,
    ROM_STATUS = 2,
    ROM_GENERATE_NONCE = 3,
    ROM_NONCE_WORD = 4,
    ROM_BOOT_TZ0 = 5,
    ROM_BOOT_IMAGE = 6,
    ROM_SEPART = 7,
    ROM_RESUME = 8,
    ROM_RANDOM = 16,
    ROM_CAPTURE_IBIC = 30,
    ROM_IBIC_WORD = 31,
    ROM_TMM = 36,
    ROM_PATCH = 37,
    ROM_PONG = 101,
    ROM_STATUS_VALUE = 102,
    ROM_NONCE_GENERATED = 103,
    ROM_NONCE_VALUE = 104,
    ROM_TZ0_READY = 105,
    ROM_RANDOM_VALUE = 116,
};

/* Control opcodes (AppleSEPControl); see SEP_EMULATION_ANALYSIS.md. */
enum {
    CTL_NOP = 0,
    CTL_TTY_IN = 10,
    CTL_SLEEP = 12,
    CTL_WAKE = 13,
    CTL_WAKE_FROM_NAP = 14,
    CTL_NAP_AWAKE = 15,
    CTL_NAP_OK = 18,
    CTL_NAP = 19,
    CTL_SECURITY_MODE = 20,
    CTL_OS_ACTIVE = 21,
    CTL_SELF_TEST = 24,
    CTL_ERASE_INSTALL = 37,
    CTL_L4_PANIC = 38,
    CTL_SEPOS_PANIC = 39,
    CTL_AP_SLEEP_READY = 42,
    CTL_ENTROPY = 54,
};

static void sep_fill(uint8_t *buf, size_t n) {
#if defined(__APPLE__)
    arc4random_buf(buf, n);
#else
    for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)(rand() & 0xff);
#endif
}

static int visible(HvSep *s) { return s->outbox_enabled && s->outbox_count; }

/* The four level lines, as the wrapper drives them. The native emulation takes
   each message as it is sent, so the inbox is always empty: the fastest
   permitted completion (Stela's choice, and within every latency budget the
   AP-side drivers have). */
static void sep_update_lines(HvSep *s) {
    int vis = visible(s);
    int want[4] = {0, 1, vis, !vis};
    for (int i = 0; i < 4; i++) {
        if (s->levels[i] != want[i]) {
            s->levels[i] = want[i];
            hv_gicv3_set_irq(s->gic, s->intid + i, want[i]);
        }
    }
}

static void sep_push(HvSep *s, HvSepFrame f) {
    if (s->outbox_count == (int)(sizeof s->outbox / sizeof *s->outbox)) {
        if (s->log) fprintf(stderr, "hengevm: sep: outbox full, dropping reply opcode %u\n", f.opcode);
        return;
    }
    int tail = (s->outbox_head + s->outbox_count) % (int)(sizeof s->outbox / sizeof *s->outbox);
    s->outbox[tail].payload = frame_to(f);
    s->outbox[tail].endpoint = 0; /* SEP messages ride ASC endpoint zero; the service is in the payload */
    s->outbox_count++;
}

/* The ROM phase (Stela's sep/rom.rs): PING, STATUS, the nonce pair, RANDOM,
   CAPTURE_IBIC and BOOT_TZ0. Everything else is left unanswered so the
   client's own timeout path runs, as with hardware that has no sepOS. */
static void sep_rom(HvSep *s, HvSepFrame f) {
    if (!s->started) {
        if (s->log) fprintf(stderr, "hengevm: sep: ROM command before start\n");
        return;
    }
    if (f.service != HV_SEP_SVC_ROM) {
        if (s->log)
            fprintf(stderr, "hengevm: sep: service %u in the ROM phase (not modelled yet)\n", f.service);
        return;
    }
    HvSepFrame r = {HV_SEP_SVC_ROM, f.tag, 0, 0, 0};
#define REPLY(oc, pm, dt)                  \
    do {                                   \
        r.opcode = (oc);                   \
        r.parameter = (pm);                \
        r.data = (dt);                     \
        sep_push(s, r);                    \
    } while (0)
    switch (f.opcode) {
    case ROM_PING:
    case ROM_STATUS:
    case ROM_GENERATE_NONCE:
    case ROM_RANDOM:
    case ROM_CAPTURE_IBIC:
        if (f.parameter || f.data) {
            if (s->log) fprintf(stderr, "hengevm: sep: ROM opcode %u with parameter/data (unsupported)\n", f.opcode);
            return;
        }
        break;
    case ROM_NONCE_WORD:
        if (f.data) return;
        if (!s->nonce_valid) {
            if (s->log) fprintf(stderr, "hengevm: sep: nonce word before generation\n");
            return;
        }
        if (f.parameter > 4) {
            if (s->log) fprintf(stderr, "hengevm: sep: nonce word %u out of range\n", f.parameter);
            return;
        }
        {
            uint32_t w;
            memcpy(&w, s->nonce + (size_t)f.parameter * 4, 4);
            REPLY(ROM_NONCE_VALUE, 0, w);
        }
        return;
    default:
        if (s->log) fprintf(stderr, "hengevm: sep: ROM opcode %u not modelled\n", f.opcode);
        return;
    }
    switch (f.opcode) {
    case ROM_PING: REPLY(ROM_PONG, 0, 0); break;
    case ROM_STATUS: REPLY(ROM_STATUS_VALUE, 0, (uint32_t)s->state); break;
    case ROM_GENERATE_NONCE:
        sep_fill(s->nonce, sizeof s->nonce);
        s->nonce_valid = 1;
        REPLY(ROM_NONCE_GENERATED, 0, (uint32_t)(sizeof s->nonce * 8));
        break;
    case ROM_RANDOM: {
        uint32_t w;
        sep_fill((uint8_t *)&w, 4);
        REPLY(ROM_RANDOM_VALUE, 0, w);
        break;
    }
    case ROM_CAPTURE_IBIC: REPLY(0, 0, ROM_CAPTURE_IBIC); break; /* capture-iBIC unsupported */
    case ROM_BOOT_TZ0:
        if (s->state != 1 || (f.parameter != 0 && f.parameter != 1)) {
            if (s->log) fprintf(stderr, "hengevm: sep: BootTz0 in state %d with firmware type %u\n", s->state, f.parameter);
            return;
        }
        s->state = 2;
        REPLY(ROM_TZ0_READY, 0, 0);
        break;
    }
#undef REPLY
}

/* The control service: only what the boot chain needs to be told nothing is
   wrong yet. NOP and SELF_TEST answer success; ENTROPY gives 32 bits. The rest
   of Stela's control model (sleep/wake/nap, OOL, erase, panic) is step 3 of
   the port; until then those requests are logged and left unanswered. */
static void sep_control(HvSep *s, HvSepFrame f) {
    if (f.tag == 0) { /* notifications are never answered */
        if (s->log) fprintf(stderr, "hengevm: sep: control notification opcode %u\n", f.opcode);
        return;
    }
    HvSepFrame r = {HV_SEP_SVC_CONTROL, f.tag, f.opcode, 0, 0};
    switch (f.opcode) {
    case CTL_NOP:
    case CTL_SELF_TEST:
        r.parameter = 0; /* success */
        sep_push(s, r);
        return;
    case CTL_ENTROPY: {
        uint32_t w;
        sep_fill((uint8_t *)&w, 4);
        r.parameter = 0;
        r.data = w;
        sep_push(s, r);
        return;
    }
    default:
        if (s->log) fprintf(stderr, "hengevm: sep: control opcode %u not modelled yet\n", f.opcode);
        return;
    }
}

static void sep_receive(HvSep *s, HvSepFrame f) {
    if (s->log)
        fprintf(stderr, "hengevm: sep: message service %u tag %u opcode %u param %u data %08llx\n", f.service, f.tag,
                f.opcode, f.parameter, (unsigned long long)f.data);
    switch (f.service) {
    case HV_SEP_SVC_ROM: sep_rom(s, f); break;
    case HV_SEP_SVC_CONTROL: sep_control(s, f); break;
    default:
        if (s->log) fprintf(stderr, "hengevm: sep: service %u not modelled yet\n", f.service);
        break;
    }
    sep_update_lines(s);
}

static void sep_write_cpu_control(HvSep *s, uint64_t v) {
    if (v & ~(RUN | CPU_CONTROL_HELD)) {
        if (s->log) fprintf(stderr, "hengevm: sep: CPU control bit %llx not modelled\n", (unsigned long long)v);
        return;
    }
    int run = (v & RUN) != 0;
    if (s->running && !run) {
        s->running = 0;
        s->halted = 1; /* the state is kept; a resume continues (Stela's model) */
        if (s->log) fprintf(stderr, "hengevm: sep: CPU stopped (halted)\n");
    }
    if (run && !s->running) {
        if (!s->started) {
            s->started = 1; /* SEPROM starts with the CPU; no HELLO is sent */
            if (s->log) fprintf(stderr, "hengevm: sep: SEPROM started\n");
        }
        s->running = 1;
        s->halted = 0;
    }
    s->cpu_control = v;
}

static uint64_t sep_read(void *opaque, uint64_t off, unsigned size) {
    HvSep *s = opaque;
    (void)size;
    switch (off) {
    case CPU_CONTROL: return s->cpu_control;
    case IDLE_STATUS: return (s->send0_set || s->outbox_count) ? 0 : 1; /* bit 0: quiescent mailboxes */
    case A2I_CONTROL: return s->a2i_control | CONTROL_EMPTY;
    case I2A_CONTROL: {
        int waiting = visible(s) ? s->outbox_count : 0;
        if (waiting > OCCUPANCY_MAX) waiting = OCCUPANCY_MAX;
        return (uint64_t)s->outbox_enabled | (uint64_t)waiting << 20 | (waiting == 0 ? CONTROL_EMPTY : 0);
    }
    case I2A_RECV0:
        if (!visible(s)) {
            if (s->log) fprintf(stderr, "hengevm: sep: load of an empty outbox\n");
            return 0;
        }
        return s->outbox[s->outbox_head].payload;
    default:
        if (s->log) fprintf(stderr, "hengevm: sep: read of unknown register +%llx (size %u)\n",
                            (unsigned long long)off, size);
        return 0;
    }
}

static void sep_write(void *opaque, uint64_t off, uint64_t v, unsigned size) {
    HvSep *s = opaque;
    (void)size;
    switch (off) {
    case CPU_CONTROL: sep_write_cpu_control(s, v); break;
    case A2I_CONTROL:
        if (v & ~CONTROL_STATUS) {
            if (s->log) fprintf(stderr, "hengevm: sep: A2I control field %llx not modelled\n", (unsigned long long)v);
            return;
        }
        s->a2i_control = v & CONTROL_ENABLE;
        break;
    case I2A_CONTROL:
        if (v & ~CONTROL_STATUS) {
            if (s->log) fprintf(stderr, "hengevm: sep: I2A control field %llx not modelled\n", (unsigned long long)v);
            return;
        }
        s->outbox_enabled = (v & CONTROL_ENABLE) != 0; /* _enableOutbox */
        break;
    case A2I_SEND0:
        s->send0 = v;
        s->send0_set = 1;
        break;
    case A2I_SEND1: {
        if (!s->send0_set) {
            if (s->log) fprintf(stderr, "hengevm: sep: send without its payload word\n");
            return;
        }
        if (!s->running) {
            if (s->log) fprintf(stderr, "hengevm: sep: mailbox send to a stopped coprocessor\n");
            return;
        }
        if (v & ~0xffull) {
            if (s->log) fprintf(stderr, "hengevm: sep: mailbox message bits above the endpoint (%llx)\n",
                                (unsigned long long)v);
            return;
        }
        /* The endpoint word commits; only endpoint zero carries SEP frames. */
        if ((uint8_t)v == 0) sep_receive(s, frame_from(s->send0));
        else if (s->log) fprintf(stderr, "hengevm: sep: message on endpoint %u (not modelled)\n", (unsigned)v);
        s->send0_set = 0;
        break;
    }
    default:
        if (s->log) fprintf(stderr, "hengevm: sep: write of unknown register +%llx = %llx (size %u)\n",
                            (unsigned long long)off, (unsigned long long)v, size);
        return;
    }
    sep_update_lines(s);
}

HvSep *hv_sep_create(HvMachine *m, HvGic *gic, uint64_t pa, int intid) {
    HvSep *s = calloc(1, sizeof *s);
    s->m = m;
    s->gic = gic;
    s->intid = intid;
    s->log = getenv("HV_SEP_LOG") != NULL;
    s->state = 1; /* SEPROM */
    for (int i = 0; i < 4; i++) s->levels[i] = -1;
    hv_machine_add_mmio(m, pa, HV_SEP_BYTES, s, sep_read, sep_write, "sep");
    sep_update_lines(s);
    if (s->log) fprintf(stderr, "hengevm: sep: ASC wrapper at %llx, lines %d..%d\n", (unsigned long long)pa, intid,
                        intid + 3);
    return s;
}

void hv_sep_poll(HvSep *s) {
    if (!s) return;
    /* Nothing is queued yet: every reply is computed when the message is sent
       (the fastest permitted completion). Later steps (sepOS boot, DMA,
       discovery advertisements) will do work here. */
    sep_update_lines(s);
}

void hv_sep_destroy(HvSep *s) { free(s); }