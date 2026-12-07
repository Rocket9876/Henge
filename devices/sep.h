#ifndef HENGEVM_SEP_H
#define HENGEVM_SEP_H

#include <stdint.h>

#include "gicv3.h"
#include "machine.h"

/* The Secure Enclave's ASC mailbox wrapper (`iop,ascwrap-v4`), emulated.
   Registers and message layout per Linux's rtkit-helper.c/apple-mailbox.c and
   the 26A434 AppleASCWrapV4; the SEP protocol behind it (frames, ROM, control
   opcodes) per the SEP_EMULATION_ANALYSIS.md at the repository root and Stela's
   stela-soc crate. Off unless HV_SEP is set; HV_SEP_LOG logs every access. */

#define HV_SEP_BYTES 0x9000 /* the wrapper's span is 0x8840; a page more */

#define HV_SEP_SVC_CONTROL 0x00
#define HV_SEP_SVC_DISCOVERY 0xfd
#define HV_SEP_SVC_BOOT 0xfe
#define HV_SEP_SVC_ROM 0xff

typedef struct HvSepMsg {
    uint64_t payload;
    uint8_t endpoint;
} HvSepMsg;

typedef struct HvSep {
    HvMachine *m;
    HvGic *gic;
    int intid; /* the four mailbox lines: intid..intid+3 (inbox!=empty, inbox empty, outbox!=empty, outbox empty) */
    int log;
    uint64_t cpu_control, a2i_control;
    int outbox_enabled, running, halted, started;
    int state; /* SEPROM state: 1 = ROM, 2 = TZ0 */
    uint8_t nonce[20];
    int nonce_valid;
    uint64_t send0;
    int send0_set;
    HvSepMsg outbox[16];
    int outbox_head, outbox_count;
    int levels[4]; /* last reported interrupt line levels */
} HvSep;

/* Builds the wrapper at pa, driving the four level lines at intid..intid+3. */
HvSep *hv_sep_create(HvMachine *m, HvGic *gic, uint64_t pa, int intid);
/* Device work each tick (none yet: replies are computed on send). */
void hv_sep_poll(HvSep *s);
void hv_sep_destroy(HvSep *s);

#endif