/*
 * osa_blkring.c — see osa_blkring.h.
 *
 * A fill-once linear capture (not a wrap ring) so an EARLY event (e.g. a
 * driver's startup PCI probe) armed before it happens is not overwritten by
 * later blocks.  Arm just before the action, dump just after.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

#include "osa_blkring.h"

typedef struct {
    uint32_t cs;    /* CS selector           */
    uint32_t lin;   /* CS.base + EIP (linear)*/
    uint32_t op;    /* first opcode dword    */
} osa_blk_t;

static osa_blk_t *osa_buf  = NULL;
static uint32_t   osa_cap  = 0;
static uint32_t   osa_head = 0;
static int        osa_armed = 0;
static int        osa_env_checked = 0;

/* Trigger-then-freeze: when a block whose first opcode dword == osa_trig runs,
 * record osa_trig_after more blocks then stop — so a late dump still holds the
 * triggering routine (e.g. the driver's PCI-present INT 1Ah) and the branch it
 * took, instead of an idle loop.  Set via OSA86_BLK_TRIG / _AFTER. */
static uint32_t   osa_trig = 0;
static uint32_t   osa_trig_after = 200000;
static uint32_t   osa_freeze = 0;   /* countdown once triggered; 0 = not yet */

static uint32_t
osa_capacity(void)
{
    const char *e = getenv("OSA86_BLKRING_N");
    uint32_t    n = e ? (uint32_t) strtoul(e, NULL, 0) : (4u << 20);
    if (n < 4096u)
        n = 4096u;
    return n;
}

static int
osa_alloc(void)
{
    if (osa_buf)
        return 1;
    osa_cap = osa_capacity();
    osa_buf = (osa_blk_t *) malloc((size_t) osa_cap * sizeof(osa_blk_t));
    if (!osa_buf) {
        fprintf(stderr, "OSA86_BLKRING: malloc(%u entries) failed\n", osa_cap);
        return 0;
    }
    return 1;
}

static uint32_t osa_dump_at_lin;   /* §mark — 0 = 끔 */
static int      osa_dump_at_done;

void
osa_blkring_arm(void)
{
    if (!osa_alloc())
        return;
    osa_head  = 0;
    osa_armed = 1;
    fprintf(stderr, "OSA86_BLKRING armed (cap=%u entries)\n", osa_cap);
}

void
osa_blkring_trigger(const char *why)
{
    if (!osa_armed || osa_freeze != 0)
        return;
    osa_freeze = osa_trig_after ? osa_trig_after : 1;
    fprintf(stderr, "OSA86_BLKRING external trigger '%s' — freezing in %u blocks\n",
            why ? why : "", osa_freeze);
}

void
osa_blkring_rec(uint32_t csv, uint32_t linv, uint32_t opv)
{
    /* Auto-arm at startup if the env asks — lets a run capture from boot. */
    if (!osa_env_checked) {
        osa_env_checked = 1;
        const char *t = getenv("OSA86_BLK_TRIG");
        if (t) osa_trig = (uint32_t) strtoul(t, NULL, 0);
        const char *ta = getenv("OSA86_BLK_TRIG_AFTER");
        if (ta) osa_trig_after = (uint32_t) strtoul(ta, NULL, 0);
        /* §mark — 우리 축의 TRAP=eip:<cs>:<ip>/ring 과 같은 좌표에서 뜨기 위한 것.
         * 주소 하나로 양축이 같은 지점의 «링 + 그 순간의 코드» 를 낸다.
         * 코드까지 뜨는 이유: C0000 은 섀도 RAM 이라 ROM 파일과 다르고, 주소만
         * 있고 바이트가 없으면 링은 해독이 안 된다(우리 축에서 실제로 겪었다). */
        const char *al = getenv("OSA86_BLK_DUMP_AT_LIN");
        if (al) osa_dump_at_lin = (uint32_t) strtoul(al, NULL, 16);
        if (getenv("OSA86_BLKRING"))
            osa_blkring_arm();
    }
    if (!osa_armed)
        return;
    /* §mark — 지정 주소에 닿으면 링과 코드를 그 자리에서 뜬다(1회). */
    if (osa_dump_at_lin && !osa_dump_at_done && linv == osa_dump_at_lin) {
        osa_dump_at_done = 1;
        fprintf(stderr, "OSA86_BLK mark %08X — 링 %llu 블록에서 덤프\n",
                linv, (unsigned long long) osa_head);
        osa_blkring_dump("/tmp/claude-1000/oracle-BLKMARK.bin");
        {   /* C0000-C7FFF 32 KB — 게스트가 실행하는 그 바이트(ram[] 섀도) */
            extern uint8_t *ram;
            FILE *mf = fopen("/tmp/claude-1000/oracle-MEMMARK.bin", "wb");
            if (mf && ram) { fwrite(ram + 0xC0000, 1, 0x8000, mf); }
            if (mf) fclose(mf);
            fprintf(stderr, "OSA86_BLK mark — C0000-C7FFF 32 KB 덤프\n");
        }
        osa_armed = 1;   /* dump 가 끄므로 다시 켠다 */
    }
    /* Wrapping ring: keep the LAST osa_cap block-starts, so a dump taken right
     * after an event holds that event and the code that led into it. */
    uint32_t i = osa_head % osa_cap;
    osa_buf[i].cs  = csv;
    osa_buf[i].lin = linv;
    osa_buf[i].op  = opv;
    osa_head++;

    if (osa_trig && opv == osa_trig && osa_freeze == 0) {
        osa_freeze = osa_trig_after ? osa_trig_after : 1;
        fprintf(stderr, "OSA86_BLKRING trigger op=%08x @lin=%08x — freezing in %u blocks\n",
                opv, linv, osa_freeze);
    }
    if (osa_freeze && --osa_freeze == 0) {
        osa_armed = 0;
        fprintf(stderr, "OSA86_BLKRING frozen (%llu total blocks)\n",
                (unsigned long long) osa_head);
        /* Auto-dump on freeze — avoids the flaky monitor command entirely. */
        const char *df = getenv("OSA86_BLK_DUMPFILE");
        if (df)
            osa_blkring_dump(df);
    }
}

void
osa_blkring_dump(const char *fn)
{
    if (!osa_buf || osa_head == 0) {
        fprintf(stderr, "OSA86_BLKRING: nothing captured (arm first)\n");
        return;
    }
    FILE *f = fopen(fn, "wb");
    if (!f) {
        fprintf(stderr, "OSA86_BLKRING: cannot open %s\n", fn);
        return;
    }
    /* Write oldest→newest.  Wrapped: start at (head % cap); else at 0. */
    uint32_t total = (osa_head < osa_cap) ? osa_head : osa_cap;
    uint32_t start = (osa_head < osa_cap) ? 0u : (osa_head % osa_cap);
    for (uint32_t k = 0; k < total; k++)
        fwrite(&osa_buf[(start + k) % osa_cap], sizeof(osa_blk_t), 1, f);
    fclose(f);
    fprintf(stderr, "OSA86_BLKRING: dumped %u entries (of %llu total) -> %s\n",
            total, (unsigned long long) osa_head, fn);
}
