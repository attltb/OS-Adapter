/*
 * ui_console.c — Layer 3 키-구동 디버그 콘솔 (DESIGN-DEBUG-PIVOT.md 기둥 2).
 *
 * 텍스트 라인 REPL: 키로 명령을 타이핑(라인 에디터) → Enter 시 파싱·실행.
 * 출력은 화면(여분 로그 모니터와 같은 화면 — render/logscreen.h) + serial 미러(헤드리스 Claude 가 stdout 직독).
 * COM2 바이트 프로토콜(checkpoint.c)을 대체 — 같은 명령 문법(qctl chk-cmd)을
 * 앱-내 텍스트 파서로 이식.  증분 1: help / log / echo / clear / cont.
 * mem·regs·poke·bp(게스트 접근)·중단점 HIT 진입은 후속 증분.
 */

#include "tools/hist.h"
#include "tools/hyb_meter.h"           /* §hyb-live — engine hybrid */
#include <string.h>
#include <stdlib.h>          /* realloc — shot 명령 프레임 복사 */
#include "ui/ui.h"
#include "ui/ui_console.h"
#include "render/logcon.h"
#include "render/logscreen.h"
#include "driver/hotkey.h"
#include "render/render_ctx.h"
#include "render/surface.h"
#include "render/fb.h"           /* host_display_dump_geometry — shot geom dump */
#include "render/postfx.h"       /* postfx_dump_geometry — shot geom dump */
#include "guest/vga/render.h"    /* vga_geom_dump — shot geom dump */
#include "driver/kbd_dev.h"
#include "tools/serial.h"
#include "tools/debug/debug_printf.h"
#include "vm.h"               /* vcpu (전역) + vcpu_rax/gpr/rip/rflags/seg_sel/set_* */
#include "guest/mmio.h"     /* guest_lin_to_phys — lin 명령 */
#include "guest/ioport.h"     /* ioport_get_read8/write8 — out/inb 명령 */
#include "guest/command.h"    /* mem_read8/write8, gpa_in_ram, _set_seg_sel, VM_GPR/SEG_* */
#include "tools/snapshot.h"   /* snapshot_save_debug (snap 명령) */
#include "guest/kbd/i8042.h"  /* i8042_ring_dump (i8042 명령) */
#include "guest/debug/irqev.h" /* irqev_dump_file (i8042 명령이 함께 덤프) */
#include "config/setup_cfg.h"  /* ff_rate — ff 명령 */
#include <stdio.h>             /* snprintf */
#include <time.h>              /* hist save — the file name */
#include "fs/meta.h"          /* meta_open/write/close — shot 명령 PPM 덤프 */
#include "guest/debug/blkring.h" /* blkring_dump_file (blkdump 명령) */
#include "guest/cpu/x86/cpu_mode.h"   /* §engine-live — engine 명령 */
#include "tools/vidcap.h"          /* §vidcap — rec 명령 */

/* ================================================================== */
/* State                                                               */
/* ================================================================== */

#define CON_INMAX    120         /* 입력 라인 최대 길이 */
#define CON_HIST     32          /* Up / Down 으로 되부르는 명령 수 */

static struct {
    char    in[CON_INMAX + 1];
    UINT32  inlen;
    BOOLEAN exit_req;
    BOOLEAN active;
    char    hist[CON_HIST][CON_INMAX + 1];   /* the lines run, a ring */
    UINT32  hn, hpos;                        /* lines ever run · where Up / Down is */
} con;

/* ---- tiny ASCII string helpers (libc 비의존) ---- */
static BOOLEAN s_eq(const char *a, const char *b){ while(*a&&*b){ if(*a!=*b) return FALSE; a++;b++; } return *a==*b; }
static char s_lower(char c){ return (c>='A'&&c<='Z') ? (char)(c+32) : c; }
static BOOLEAN s_ieq(const char *a, const char *b){ while(*a&&*b){ if(s_lower(*a)!=s_lower(*b)) return FALSE; a++;b++; } return *a==*b; }

/* ================================================================== */
/* Output ring → 화면 + serial 미러                                    */
/* ================================================================== */

/* 콘솔 출력은 호스트 로그 링에만 쓴다(serial).  화면엔 별도 버퍼가 아니라 그
 * 링의 라이브 tail 을 그린다(render/logcon.c) — 그래서 덤프 명령(regs/mem 등)이
 * serial 로 쓰는 출력도 콘솔에 자동으로 보이고, 콘솔 I/O 도 Host Log 앱에 보인다
 * (단일 store).  베어메탈도 콘솔 하나로 전부 관찰. */
static void con_putline(const char *str)
{
    serial_print_src(LOG_SRC_CON_OUT, str);
    serial_print_src(LOG_SRC_CON_OUT, "\n");
}

/* ================================================================== */
/* 명령 파서 / 실행                                                    */
/* ================================================================== */

/* 공백으로 토큰 분리 (line 을 in-place null-terminate).  최대 maxtok. */
static UINT32 tokenize(char *line, char *tok[], UINT32 maxtok)
{
    UINT32 n = 0;
    char *p = line;
    while (*p && n < maxtok) {
        while (*p == ' ') p++;
        if (!*p) break;
        tok[n++] = p;
        while (*p && *p != ' ') p++;
        if (*p) *p++ = 0;
    }
    return n;
}

/* Fast Forward (DESIGN-PACER §10 · code name «turbo»):  ff = toggle at the Setup rate (ff_rate) ·
 * ff 2|4|8 = on at that rate · ff off.  The vCPU applies it at its next pace point, after 'cont'. */
static void cmd_ff(UINT32 n, char *tok[])
{
    extern int jit_ff_set(UINT32 n);
    extern UINT32 jit_ff_get(void);
    UINT32 want;
    if (n >= 2) {
        if (s_ieq(tok[1], "off") || s_ieq(tok[1], "1")) want = 1;
        else if (s_ieq(tok[1], "2")) want = 2;
        else if (s_ieq(tok[1], "4")) want = 4;
        else if (s_ieq(tok[1], "8")) want = 8;
        else { con_putline("usage: ff [2|4|8|off]"); return; }
    } else {
        const setup_cfg_t *sc = setup_cfg_get();
        want = jit_ff_get() > 1 ? 1 : (sc && sc->ff_rate ? sc->ff_rate : 4);
    }
    const int on = jit_ff_set(want);
    char line[48];
    if (on < 0)      snprintf(line, sizeof line, "fast forward: not with JIT_PACE=2/3");
    else if (on > 1) snprintf(line, sizeof line, "fast forward: on x%d", on);
    else             snprintf(line, sizeof line, "fast forward: off");
    con_putline(line);
}

/* rec [start|stop] — §vidcap 동영상 녹화 (게스트 화면 · G 축) · 인자 없으면 켜고 끄기 */
static void cmd_rec(UINT32 n, char *tok[])
{
    char line[192];
    BOOLEAN on = vidcap_active();
    if (n >= 2 && s_ieq(tok[1], "start")) on = FALSE;
    else if (n >= 2 && s_ieq(tok[1], "stop")) on = TRUE;
    else if (n >= 2) { con_putline("usage: rec [start|stop]"); return; }
    if (on) vidcap_stop(line, sizeof line); else vidcap_start(line, sizeof line);
    con_putline(line);
}

/* hist — what is recorded all the time but kept out of the log (tools/hyb_meter.c §hist) */
static void cmd_hist(UINT32 n, char *tok[])
{
    const char *w = n >= 2 ? tok[1] : "", *a = n >= 3 ? tok[2] : "";
    const int k = atoi(a);
    const UINT32 max = k > 0 ? (UINT32)k : 30u;
    const int kind = hist_kind_by_name(a);
    if (s_ieq(w, "events") && s_ieq(a, "sum")) hist_events_sum(con_putline);
    else if (s_ieq(w, "events") && kind >= 0) { const int m = n >= 4 ? atoi(tok[3]) : 0; hist_events(con_putline, kind, m > 0 ? (UINT32)m : 30u); }
    else if (s_ieq(w, "events") && (n < 3 || k > 0)) hist_events(con_putline, -1, max);
    else if (s_ieq(w, "engine") && s_ieq(a, "sum")) hyb_hist_sum(con_putline);
    else if (s_ieq(w, "engine") && (n < 3 || k > 0)) hyb_hist_engine(con_putline, max);
    else if (s_ieq(w, "load") && (n < 3 || k > 0)) hyb_hist_load(con_putline, max);
    else if (s_ieq(w, "save")) {
        char p[48], line[96];
        time_t t = time(NULL); struct tm tm = *localtime(&t);
        strftime(p, sizeof p, "/HIST-%Y%m%d-%H%M%S.TXT", &tm);
        if (hyb_hist_save(p)) snprintf(line, sizeof line, "hist: wrote %s in the machine's folder", p + 1);
        else snprintf(line, sizeof line, "hist: could not write %s", p + 1);
        con_putline(line);
    } else {
        con_putline("usage: hist events [n]   the last n events of every kind (30), in order");
        con_putline("       hist events <video|sound|timer|disk|late|state|fault> [n]   one kind only;  hist events sum   how many");
        con_putline("       hist engine [n]   the last n engine switches (30), and why each happened");
        con_putline("       hist engine sum   how often for each reason, and the time on each engine");
        con_putline("       hist load [n]     the last n tenths of a second (30, up to 100): busy, exits, device accesses");
        con_putline("       hist save         all of it to a file in the machine's folder");
    }
}
/* engine [jit|hv] — 실행 엔진을 라이브로 (§engine-live) · 인자 없으면 지금 엔진 */
static void cmd_engine(UINT32 n, char *tok[])
{
    char line[160];
    if (n < 2) { snprintf(line, sizeof line, "mode %s - engine %s", vcpu_mode_name(), vcpu_engine_name(vcpu_cpu())); con_putline(line); return; }
    vcpu_cpu_t want;
    if (s_ieq(tok[1], "hybrid")) {                     /* §hyb-live — Setup ▶ Engine = Hybrid 와 같은 길 (Setup 값은 안 바꾼다) */
        if (vcpu_cpu_switch_block()) { snprintf(line, sizeof line, "engine: refused - %s", vcpu_cpu_switch_block()); con_putline(line); return; }
        hyb_hybrid_set(TRUE);
        con_putline("engine: -> Hybrid (applies at the next loop top, after cont)");
        return;
    }
    if (s_ieq(tok[1], "jit")) want = VCPU_CPU_JIT_ONLY;
    else if (s_ieq(tok[1], "hv")) want = VCPU_CPU_HV_ONLY;
    else { con_putline("usage: engine [jit|hv|hybrid]"); return; }
    if (vcpu_cpu_switch_block()) { snprintf(line, sizeof line, "engine: refused - %s", vcpu_cpu_switch_block()); con_putline(line); return; }
    hyb_hybrid_set(FALSE);
    if (vcpu_cpu_request(want) < 0) snprintf(line, sizeof line, "engine: refused - %s", vcpu_cpu_switch_block());
    else snprintf(line, sizeof line, "engine: -> %s (applies at the next loop top, after cont)", vcpu_cpu_name(want));
    con_putline(line);
}

static void cmd_help(void)
{
    con_putline("commands: help  regs  mem <gpa> [len]  poke <gpa> <hex>  setreg <r> <hex>");
    con_putline("          out <port> <hex>  inb <port> [n]   (guest I/O bus; '--' = not decoded)");
    con_putline("          log [name [on|off]]|all  snap  load <slot>  keysnap <key>  i8042  blkdump  shot");
    con_putline("          autoflush [on|off]  echo <text>  ff [2|4|8|off]  engine [jit|hv|hybrid]  rec [start|stop]  cont");
    con_putline("          hist [events|engine|load|save]   (recorded all the time: what happened, why the engine switched)");
    con_putline("          mg [fast|off]  drag [amp step|off]  ('log' lists classes; 'log <name>' toggles)");
}

/* log                  — list every debug class + on/off (the live
 *                         dbg_class_enabled[] vector)
 * log <name>           — toggle one class
 * log <name> on|off    — set one class
 * log all on|off       — set every class */
static void cmd_log(UINT32 n, char *tok[])
{
    if (n == 1) {
        for (int i = 0; i < DBG_CLS_COUNT; i++) {
            const char *nm = debug_class_name(i);
            if (!nm) continue;
            char b[40]; UINT32 k = 0;
            b[k++] = ' '; b[k++] = ' ';
            for (int j = 0; nm[j] && nm[j] != ' ' && k < 30; j++) b[k++] = nm[j];
            b[k++] = ' '; b[k++] = '='; b[k++] = ' ';
            const char *st = debug_class_is_on(i) ? "ON" : "off";
            for (int j = 0; st[j]; j++) b[k++] = st[j];
            b[k] = 0; con_putline(b);
        }
        return;
    }
    if (s_ieq(tok[1], "all")) {
        BOOLEAN on = (n >= 3) && (s_ieq(tok[2], "on") || s_eq(tok[2], "1"));
        for (int i = 0; i < DBG_CLS_COUNT; i++) debug_class_set((dbg_class_t)i, on);
        con_putline(on ? "log: all classes ON" : "log: all classes off");
        return;
    }
    int cls = debug_class_by_name(tok[1]);
    if (cls < 0) { con_putline("log: unknown class ('log' to list)"); return; }
    BOOLEAN on = (n >= 3) ? (s_ieq(tok[2], "on") || s_eq(tok[2], "1"))
                          : !debug_class_is_on(cls);     /* no value = toggle */
    debug_class_set((dbg_class_t)cls, on);
    char msg[48]; UINT32 k = 0; const char *pfx = "log ";
    for (int j = 0; pfx[j]; j++) msg[k++] = pfx[j];
    for (int j = 0; tok[1][j] && k < 40; j++) msg[k++] = tok[1][j];
    const char *st = on ? " ON" : " off";
    for (int j = 0; st[j]; j++) msg[k++] = st[j];
    msg[k] = 0; con_putline(msg);
}

static void cmd_echo(char *line_after_verb)
{
    con_putline(line_after_verb ? line_after_verb : "");
}

/* ---- hex format/parse helpers ---- */
static char *cat_str(char *p, const char *s) { while (*s) *p++ = *s++; return p; }
static char *cat_hex(char *p, UINT64 v, int digits) {
    for (int i = digits - 1; i >= 0; i--) { int nib = (int)((v >> (i*4)) & 0xf); *p++ = nib < 10 ? (char)('0'+nib) : (char)('a'+nib-10); }
    return p;
}
static int hexnib(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}
static UINT64 parse_hex(const char *s) {
    UINT64 v = 0; if (s[0]=='0' && (s[1]=='x'||s[1]=='X')) s += 2;
    for (int d; (d = hexnib(*s)) >= 0; s++) v = (v << 4) | (UINT64)d;
    return v;
}

static void cmd_regs(void)
{
    if (!vcpu) { con_putline("regs: no vcpu"); return; }
    char b[128], *p;
    p = b; p = cat_str(p,"AX="); p = cat_hex(p,(UINT16)vcpu_rax(vcpu),4);
    p = cat_str(p," BX="); p = cat_hex(p,(UINT16)vcpu_gpr(vcpu,VM_GPR_RBX),4);
    p = cat_str(p," CX="); p = cat_hex(p,(UINT16)vcpu_gpr(vcpu,VM_GPR_RCX),4);
    p = cat_str(p," DX="); p = cat_hex(p,(UINT16)vcpu_gpr(vcpu,VM_GPR_RDX),4); *p=0; con_putline(b);
    p = b; p = cat_str(p,"SI="); p = cat_hex(p,(UINT16)vcpu_gpr(vcpu,VM_GPR_RSI),4);
    p = cat_str(p," DI="); p = cat_hex(p,(UINT16)vcpu_gpr(vcpu,VM_GPR_RDI),4);
    p = cat_str(p," BP="); p = cat_hex(p,(UINT16)vcpu_gpr(vcpu,VM_GPR_RBP),4);
    p = cat_str(p," SP="); p = cat_hex(p,(UINT16)vcpu_rsp(vcpu),4); *p=0; con_putline(b);
    p = b; p = cat_str(p,"DS="); p = cat_hex(p,vcpu_seg_sel(vcpu,VM_SEG_DS),4);
    p = cat_str(p," ES="); p = cat_hex(p,vcpu_seg_sel(vcpu,VM_SEG_ES),4);
    p = cat_str(p," SS="); p = cat_hex(p,vcpu_seg_sel(vcpu,VM_SEG_SS),4);
    p = cat_str(p," CS="); p = cat_hex(p,vcpu_seg_sel(vcpu,VM_SEG_CS),4); *p=0; con_putline(b);
    p = b; p = cat_str(p,"IP="); p = cat_hex(p,(UINT16)vcpu_rip(vcpu),4);
    p = cat_str(p," FL="); p = cat_hex(p,(UINT16)vcpu_rflags(vcpu),4);
    /* 32-bit code: the 16-bit view hides where a VxD spins — full EIP/ESP too. */
    p = cat_str(p,"  EIP="); p = cat_hex(p,(UINT32)vcpu_rip(vcpu),8);
    p = cat_str(p," ESP="); p = cat_hex(p,(UINT32)vcpu_rsp(vcpu),8);
    p = cat_str(p," EAX="); p = cat_hex(p,(UINT32)vcpu_rax(vcpu),8);
    p = cat_str(p," ECX="); p = cat_hex(p,(UINT32)vcpu_gpr(vcpu,VM_GPR_RCX),8);
    p = cat_str(p," EDX="); p = cat_hex(p,(UINT32)vcpu_gpr(vcpu,VM_GPR_RDX),8); *p=0; con_putline(b);
    /* Segment hidden state (base/limit/attr) — reveals unreal-mode 4GB
     * limits vs. a KVM real-mode clamp to 0xFFFF (the post-resume font-load
     * flat-access suspect).  Live values via the backend's get_seg. */
    static const struct { int which; const char *nm; } segs[] = {
        { VM_SEG_DS, "DS" }, { VM_SEG_ES, "ES" },
        { VM_SEG_SS, "SS" }, { VM_SEG_CS, "CS" },
    };
    for (UINTN i = 0; i < sizeof(segs)/sizeof(segs[0]); i++) {
        vm_seg_t s = vcpu_seg(vcpu, segs[i].which);
        p = b; p = cat_str(p, segs[i].nm);
        p = cat_str(p, " base="); p = cat_hex(p, s.base, 8);
        p = cat_str(p, " lim=");  p = cat_hex(p, s.limit, 8);
        p = cat_str(p, " attr="); p = cat_hex(p, s.attrib, 4);
        *p = 0; con_putline(b);
    }
}

/* mem <hexgpa> [hexlen] — guest physical hex dump (16/line, capped). */
static void cmd_mem(UINT32 n, char *tok[])
{
    if (n < 2) { con_putline("usage: mem <hexgpa> [hexlen]"); return; }
    UINT32 gpa = (UINT32)parse_hex(tok[1]);
    UINT32 len = (n >= 3) ? (UINT32)parse_hex(tok[2]) : 64;
    if (len == 0) len = 16;
    if (len > 256) len = 256;            /* console cap */
    for (UINT32 off = 0; off < len; off += 16) {
        char b[120], *p = b;
        p = cat_hex(p, gpa + off, 8); p = cat_str(p, ": ");
        for (UINT32 i = 0; i < 16 && off + i < len; i++) {
            UINT32 a = gpa + off + i;
            if (!gpa_in_ram(a, 1)) { p = cat_str(p, "?? "); continue; }
            p = cat_hex(p, mem_read8(a), 2); *p++ = ' ';
        }
        *p = 0; con_putline(b);
    }
}

/* lin <hexlin> [hexlen] — dump guest memory by LINEAR address, walking the
 * guest page tables (guest_lin_to_phys) to find each byte.
 *
 * `regs` and the BLKRING trace both report LINEAR addresses (CS.base + IP).
 * Under a paging guest — Win3.1 386 enhanced mode, any 32-bit OS — those are
 * not the GPAs `mem` takes, so dumping the linear value as a GPA silently
 * shows unrelated memory and reads as "the code is all zeroes".  Translating
 * per byte (not per line) keeps the dump correct across a page boundary. */
static void cmd_lin(UINT32 n, char *tok[])
{
    if (n < 2) { con_putline("usage: lin <hexlin> [hexlen]"); return; }
    UINT32 lin = (UINT32)parse_hex(tok[1]);
    UINT32 len = (n >= 3) ? (UINT32)parse_hex(tok[2]) : 64;
    if (len == 0) len = 16;
    if (len > 256) len = 256;            /* console cap, same as mem */
    for (UINT32 off = 0; off < len; off += 16) {
        char b[140], *p = b;
        UINT32 l = lin + off, phys = 0;
        p = cat_hex(p, l, 8); p = cat_str(p, " -> ");
        if (!guest_lin_to_phys(vcpu, l, &phys)) {
            p = cat_str(p, "unmapped"); *p = 0; con_putline(b); continue;
        }
        p = cat_hex(p, phys, 8); p = cat_str(p, ": ");
        for (UINT32 i = 0; i < 16 && off + i < len; i++) {
            UINT32 pa;
            if (!guest_lin_to_phys(vcpu, l + i, &pa) || !gpa_in_ram(pa, 1)) {
                p = cat_str(p, "?? "); continue;
            }
            p = cat_hex(p, mem_read8(pa), 2); *p++ = ' ';
        }
        *p = 0; con_putline(b);
    }
}

/* poke <hexgpa> <hexbytes> — write contiguous bytes (e.g. poke 7c00 a5 or a53cff). */
static void cmd_poke(UINT32 n, char *tok[])
{
    if (n < 3) { con_putline("usage: poke <hexgpa> <hexbytes>"); return; }
    UINT32 gpa = (UINT32)parse_hex(tok[1]);
    const char *h = tok[2]; if (h[0]=='0' && (h[1]=='x'||h[1]=='X')) h += 2;
    UINT32 cnt = 0;
    while (h[0] && h[1]) {
        int hi = hexnib(h[0]), lo = hexnib(h[1]);
        if (hi < 0 || lo < 0) { con_putline("poke: bad hex"); return; }
        h += 2;
        UINT32 a = gpa + cnt;
        if (!gpa_in_ram(a, 1)) { con_putline("poke: out of range"); return; }
        mem_write8(a, (UINT8)((hi << 4) | lo)); cnt++;
    }
    char b[64], *p = cat_str(b, "poked "); p = cat_hex(p, cnt, 1);
    p = cat_str(p, " byte(s) @ "); p = cat_hex(p, gpa, 8); *p = 0; con_putline(b);
}

/* out <hexport> <hexbytes...> — drive one or more byte writes onto the guest
 * I/O bus, exactly where a guest OUT lands (the port's registered handler).
 * inb <hexport> [count] — the read side.
 *
 * ★These are the I/O-space twins of poke/mem, and they exist for the same
 * reason: to put a device into a state the guest has not driven it into, and
 * to read back what the guest would read.  The console has the guest paused,
 * so the writes land between guest instructions.
 *
 * ★What they are NOT: a way to fake a measurement.  A device state reached by
 * typing here is a state the RUN did not produce — say so wherever the result
 * is written down, the way a grafted snapshot has to be declared
 * (docs/platform/DESIGN-86BOX-SNAPSHOT.md D5). */
static void cmd_out(UINT32 n, char *tok[])
{
    if (n < 3) { con_putline("usage: out <hexport> <hexbytes>"); return; }
    UINT16 port = (UINT16)parse_hex(tok[1]);
    const char *h = tok[2]; if (h[0]=='0' && (h[1]=='x'||h[1]=='X')) h += 2;
    UINT32 cnt = 0;
    while (h[0] && h[1]) {
        int hi = hexnib(h[0]), lo = hexnib(h[1]);
        if (hi < 0 || lo < 0) { con_putline("out: bad hex"); return; }
        h += 2;
        ioport_write8_fn f = ioport_get_write8(port);
        if (!f) { con_putline("out: nobody decodes that port"); return; }
        f(port, (UINT8)((hi << 4) | lo));
        cnt++;
    }
    char b[64], *p = cat_str(b, "out "); p = cat_hex(p, port, 4);
    p = cat_str(p, " x"); p = cat_hex(p, cnt, 1); *p = 0; con_putline(b);
}

static void cmd_inb(UINT32 n, char *tok[])
{
    if (n < 2) { con_putline("usage: inb <hexport> [count]"); return; }
    UINT16 port = (UINT16)parse_hex(tok[1]);
    UINT32 cnt  = (n >= 3) ? (UINT32)parse_hex(tok[2]) : 1;
    if (cnt == 0 || cnt > 16) cnt = 1;
    char b[96], *p = cat_str(b, "inb "); p = cat_hex(p, port, 4); p = cat_str(p, ": ");
    for (UINT32 i = 0; i < cnt; i++) {
        ioport_read8_fn f = ioport_get_read8((UINT16)(port + i));
        /* ★"nobody decodes it" is a different answer from "it read 0xFF", and
         * the difference is the whole point in a relocation check — so print
         * the two differently instead of letting the bus pull-up hide it. */
        if (!f) { p = cat_str(p, "-- "); continue; }
        p = cat_hex(p, f((UINT16)(port + i)), 2); *p++ = ' ';
    }
    *p = 0; con_putline(b);
}

/* setreg <reg> <hexval> — write the low 16 bits of a guest register. */
static void cmd_setreg(UINT32 n, char *tok[])
{
    if (n < 3) { con_putline("usage: setreg <ax|bx|..|sp|ip|cs|ds|..> <hexval>"); return; }
    if (!vcpu) { con_putline("setreg: no vcpu"); return; }
    const char *r = tok[1];
    UINT16 v = (UINT16)parse_hex(tok[2]);
    #define LO16(old) (((old) & ~(UINT64)0xFFFF) | v)
    if      (s_ieq(r,"ax")) vcpu_set_rax(vcpu, LO16(vcpu_rax(vcpu)));
    else if (s_ieq(r,"bx")) vcpu_set_gpr(vcpu, VM_GPR_RBX, LO16(vcpu_gpr(vcpu,VM_GPR_RBX)));
    else if (s_ieq(r,"cx")) vcpu_set_gpr(vcpu, VM_GPR_RCX, LO16(vcpu_gpr(vcpu,VM_GPR_RCX)));
    else if (s_ieq(r,"dx")) vcpu_set_gpr(vcpu, VM_GPR_RDX, LO16(vcpu_gpr(vcpu,VM_GPR_RDX)));
    else if (s_ieq(r,"si")) vcpu_set_gpr(vcpu, VM_GPR_RSI, LO16(vcpu_gpr(vcpu,VM_GPR_RSI)));
    else if (s_ieq(r,"di")) vcpu_set_gpr(vcpu, VM_GPR_RDI, LO16(vcpu_gpr(vcpu,VM_GPR_RDI)));
    else if (s_ieq(r,"bp")) vcpu_set_gpr(vcpu, VM_GPR_RBP, LO16(vcpu_gpr(vcpu,VM_GPR_RBP)));
    else if (s_ieq(r,"sp")) vcpu_set_rsp(vcpu, LO16(vcpu_rsp(vcpu)));
    else if (s_ieq(r,"ip")) vcpu_set_rip(vcpu, LO16(vcpu_rip(vcpu)));
    else if (s_ieq(r,"ds")) _set_seg_sel(vcpu, VM_SEG_DS, v);
    else if (s_ieq(r,"es")) _set_seg_sel(vcpu, VM_SEG_ES, v);
    else if (s_ieq(r,"ss")) _set_seg_sel(vcpu, VM_SEG_SS, v);
    else if (s_ieq(r,"cs")) _set_seg_sel(vcpu, VM_SEG_CS, v);
    else if (s_ieq(r,"fs")) _set_seg_sel(vcpu, VM_SEG_FS, v);
    else if (s_ieq(r,"gs")) _set_seg_sel(vcpu, VM_SEG_GS, v);
    else { con_putline("setreg: unknown reg"); return; }
    #undef LO16
    con_putline("setreg ok");
}

/* autoflush [on|off] — arm/disarm the serial-log ring auto-flush (fs/meta.c).
 * No argument reports the current state.  Off by default; this is the runtime
 * twin of LOG_AUTOFLUSH=1 at launch. */
static void cmd_autoflush(UINT32 n, char *tok[])
{
    if (n >= 2) meta_log_autoflush_set(s_ieq(tok[1], "on") || s_eq(tok[1], "1"));
    con_putline(meta_log_autoflush_get()
                ? "autoflush ON — ring drains to /HLOG###.TXT before it wraps"
                : "autoflush off");
}

static void cmd_snap(void)
{
    EFI_STATUS st = snapshot_save_debug_on_vcpu();
    con_putline(EFI_ERROR(st) ? "snap: FAILED" : "snap: saved /SNAPSHOT/SNAPDBG.BIN");
}

/* load <slot> — 슬롯(0~63, 255 = SNAPINIT.BIN)을 UI 와 «같은 진입점» 으로 로드한다.
 * 헤드리스에서는 `prun cmd load 1` 로 원하는 순간에 건다 (옛 JIT_SNAP_LOAD_AT=<초> 대체). */
static void cmd_load(UINT32 n, char *tok[])
{
    if (n < 2) { con_putline("usage: load <slot 0-63|255>"); return; }
    char *end = NULL;
    unsigned long slot = strtoul(tok[1], &end, 0);
    if (!end || *end || (slot >= SNAPSHOT_MAX_SLOTS && slot != SNAPSHOT_INIT_PSEUDO_SLOT)) {
        con_putline("load: bad slot"); return;
    }
    EFI_STATUS st = snapshot_load_on_vcpu((UINT8)slot);
    con_putline(EFI_ERROR(st) ? "load: FAILED" : "load: done");
}

/* keysnap <enter|esc|tab|space|HH> — press+release one key INTO THE GUEST, then
 * save the debug snapshot.
 *
 * This is the console twin of vmm_test.c's `keysnap` directive.  That one lives
 * on the KEY_PATH file channel, which only exists when the VMM runs as a
 * host process (prun / dev-run-vmm).  Under qrun the VMM runs INSIDE the
 * appliance VM, so nothing on the host can write that file and the whole
 * bake-the-trigger step of DEBUG-INFRA §8.1 was unavailable on the one harness
 * that needs no privileges — i.e. the only one a bisection loop can drive
 * unattended.
 *
 * Why press the key here rather than snapshot first and press on resume: the
 * budget in §8.2 counts GUEST INSTRUCTIONS from the resume point.  With the key
 * arriving afterwards, the count spent spinning in the app's idle message loop
 * is set by wall-clock — so the same N lands on a different instruction every
 * run and §8.3's "same N twice must give the same first-HV CS:IP" fails by
 * construction.  Pressing while the console holds the guest STOPPED leaves the
 * scancode sitting in the i8042 output buffer, and the snapshot captures it
 * there: every resume then starts from one identical pending keystroke.
 *
 * The break code is emitted before the save too — a snapshot holding only the
 * make would resume into a guest that believes the key is still held. */
static void cmd_keysnap(UINT32 n, char *tok[])
{
    if (n < 2) { con_putline("usage: keysnap <enter|esc|tab|space|HH>"); return; }

    UINT16 sc;
    if      (s_ieq(tok[1], "enter") || s_ieq(tok[1], "ret")) sc = 0x1C;
    else if (s_ieq(tok[1], "esc"))                           sc = 0x01;
    else if (s_ieq(tok[1], "tab"))                           sc = 0x0F;
    else if (s_ieq(tok[1], "space"))                         sc = 0x39;
    else                                                     sc = (UINT16)parse_hex(tok[1]);
    if (!sc) { con_putline("keysnap: bad key"); return; }

    /* Straight into the GUEST's i8042 output queue — not kbd_dev_key_down().
     * kbd_dev's emit_make/emit_break are documented "into buffer, not into
     * guest": the host input router drains that buffer and, with the debug
     * console up, routes it to the CONSOLE.  Measured 2026-08-06: the first
     * console command after a resume came back as `lcont` / `lkeysnap enter`,
     * i.e. a stray scancode landing in the console's own line editor, and the
     * guest queue stayed empty — the snapshot then carried no pending key and
     * resuming did nothing.  i8042_inject_kbd_byte() is the guest-side queue,
     * which is what has to be non-empty when the snapshot is taken. */
    i8042_inject_kbd_byte((UINT8)(sc & 0xFF));          /* make  */
    i8042_inject_kbd_byte((UINT8)((sc & 0xFF) | 0x80)); /* break */
    i8042_raise_kbd_irq_now();   /* spark IRQ1 so the first byte is deliverable */

    EFI_STATUS st = snapshot_save_debug();
    char msg[64]; char *p = msg;
    p = cat_str(p, "keysnap: sc=");
    p = cat_hex(p, sc, 2);
    p = cat_str(p, EFI_ERROR(st) ? " queued, SAVE FAILED"
                                 : " queued + /SNAPSHOT/SNAPDBG.BIN");
    *p = 0; con_putline(msg);
}

/* srt — save->load->save round-trip self-check on the LIVE (e.g. resumed)
 * guest.  Names every module whose restore is not byte-idempotent (see the
 * "[SNAP] diff in module ..." lines in the host log).  Uses slots 0/1 as scratch.
 *
 * ★A diff is a LEAD, not a verdict.  "Anything but i8042 means lossy" was too
 * strong — three distinct causes produce one, and only the last is a defect:
 *
 *   - By design.  i8042's load injects modifier-release breaks, so its ring
 *     legitimately differs between the two saves.
 *   - Observer effect.  This command is typed at a keyboard-driven console, so
 *     the very keystrokes that launched it are still in flight.  `irouter`
 *     diffs on its UI event ring for that reason (measured: ev_buf entries
 *     holding scancodes 0x38 / 0x1c — the Alt of Ctrl+Alt+B and the Enter that
 *     submitted "srt").  Reaching srt by a non-keyboard path should clear it.
 *   - Precision of a DERIVED field.  A value recomputed from a clock can land a
 *     unit off if save and load convert in opposite directions; that is a real
 *     gap but not lost state.  pit's count was exactly this and now carries its
 *     cycle phase instead (pit.c payload comment).
 *
 * So: decode the diffed bytes and ask which of the three it is before calling a
 * module lossy.  The engine convention that actually holds is the payload's own
 * round-trip, not the absence of any diff at all. */
static void cmd_srt(void)
{
    con_putline("srt: save->load->save round-trip — see [SNAP] lines in host log");
    EFI_STATUS st = snapshot_self_check_on_vcpu(0);
    con_putline(EFI_ERROR(st)
        ? "srt: DIFF — inspect [SNAP] diff-in-module lines; i8042 + irouter are "
          "expected here (by design / console keystrokes in flight)"
        : "srt: byte-identical round-trip OK (no lossy module)");
}

static void cmd_i8042(UINT32 n, char *tok[])
{
    if (n >= 2 && s_ieq(tok[1], "arm")) {
        i8042_ring_arm();              /* one-shot auto-dump at next aux desync */
        con_putline("i8042: auto-dump ARMED — use the mouse; ring dumps at the shift");
        return;
    }
    if (n >= 2 && s_ieq(tok[1], "serial")) {
        i8042_ring_dump();             /* old serial dump (quick peek, small ring) */
        con_putline("i8042: ring dumped to serial above");
        return;
    }
    /* Default: binary dump to META (32k-entry ring is impractical on serial).
     * Pair it with the comprehensive IRQ ring so the mouse-byte view and the
     * PIC/ISR view come from the same instant. */
    i8042_ring_dump_file();            /* /I8042.BIN (tools/decode-i8042.py) */
    irqev_dump_file();                 /* /IRQEV.BIN (tools/decode-irqev.py) */
    con_putline("i8042: wrote /I8042.BIN + /IRQEV.BIN to META");
}

/* Synthetic mouse generator toggle (dev diagnostic — src/host/sdl_input.c).
 * `mg` / `mg fast` start a hands-free vertical oscillation; `mg off` stops. */
extern void host_mousegen_start(int fast);
extern void host_mousegen_stop(void);
static void cmd_mg(UINT32 n, char *tok[])
{
    if (n >= 2 && s_ieq(tok[1], "off")) {
        host_mousegen_stop();
        con_putline("mg: synthetic mouse OFF");
        return;
    }
    int fast = (n >= 2 && s_ieq(tok[1], "fast"));
    host_mousegen_start(fast);
    con_putline(fast ? "mg: synthetic mouse ON (fast) - 'mg off' to stop"
                     : "mg: synthetic mouse ON (slow) - 'mg off' to stop");
}

/* Synthetic DRAG generator toggle (dev diagnostic — src/host/sdl_input.c).
 * Holds the left button and jogs the pointer L/R at the same coordinates (a
 * hands-free window drag to reproduce the Win3.1 Cirrus drag-corruption).
 *   drag                — toggle on/off (defaults amp=120 step=12)
 *   drag <amp> [step]   — (re)start with amplitude/step in px
 *   drag off            — stop
 * Position the pointer over the target window's title bar FIRST.  Runs on a
 * host thread; leave the console (`cont`) so the guest runs while it drags. */
extern void host_draggen_start(int amp, int step);
extern void host_draggen_stop(void);
extern int  host_draggen_active(void);
static UINT32 parse_dec(const char *s)
{
    UINT32 v = 0; while (*s >= '0' && *s <= '9') { v = v*10 + (UINT32)(*s - '0'); s++; }
    return v;
}
static void cmd_drag(UINT32 n, char *tok[])
{
    if (n >= 2 && s_ieq(tok[1], "off")) {
        host_draggen_stop();
        con_putline("drag: OFF");
        return;
    }
    if (n == 1 && host_draggen_active()) {        /* bare `drag` while running → toggle off */
        host_draggen_stop();
        con_putline("drag: OFF (toggle)");
        return;
    }
    int amp  = (n >= 2) ? (int)parse_dec(tok[1]) : 120;
    int step = (n >= 3) ? (int)parse_dec(tok[2]) : 12;
    host_draggen_stop();                          /* restart cleanly if already running */
    host_draggen_start(amp, step);
    con_putline("drag: ON (L/R hold-drag) - aim at a title bar, 'cont', watch; "
                "'drag'/'drag off' to stop");
}

/* blkdump — write the JIT block-start trail to /BLKRING.BIN on demand (the
 * freeze bundle covers wedges; this catches the cases that run to completion,
 * e.g. a snapshot resume that proceeds normally).  No-op unless JIT_BLKRING=1. */
static void cmd_blkdump(void)
{
    blkring_dump_file();
    con_putline("blkdump: wrote /BLKRING.BIN (no-op unless JIT_BLKRING=1)");
}

/* decimal formatter (cat_hex has no decimal sibling; PPM header needs it). */
static char *cat_dec(char *p, UINT32 v)
{
    char t[12]; int k = 0;
    if (v == 0) { *p++ = '0'; return p; }
    while (v && k < 12) { t[k++] = (char)('0' + v % 10); v /= 10; }
    while (k) *p++ = t[--k];
    return p;
}

/* shot — dump the guest screen (guest_surface = the VGA/VBE model's decoded
 * frame) to /CSHOTnnn.PPM on META.  We capture guest_surface, NOT composite_
 * surface: opening the console puts the UI in CONSOLE mode, where the compositor
 * shows the fullscreen console (LAYER_HYPERVISOR_ONLY) and composite_surface no
 * longer holds the guest frame — but guest_surface still carries the last
 * rendered guest image (the guest is paused while the console is up, so it stays
 * the frame we want to inspect, e.g. a corrupted Win3.1 desktop).
 * Portable, exactly like snap/blkdump/i8042: no host-file / fopen dependency, so
 * it works on bare metal too (pull the disk, read the FAT meta partition).
 * §shot-pub — reads the PUBLISHED guest frame (what is on screen), not
 * guest_surface: since 3afc6425 guest_surface is the slot the render worker is
 * drawing the next frame into, and the worker keeps rendering while the console
 * is up (re-renders are not guaranteed idempotent — Voodoo frames are redrawn
 * from scratch), so reading it saved half-drawn frames.  Same copy-and-verify
 * as screenshot.c: the publisher never writes the published slot, so a copy is
 * whole when the published seq is unchanged across it; the presenter's pin
 * (guest_read_slot) is left alone. */
static void cmd_shot(void)
{
    static UINT32 *frame;                    /* w*h copy of the published frame */
    static UINTN   frame_cap;
    UINT32 w = 0, h = 0;
    for (int tries = 0; ; tries++) {
        UINT32 seq0 = 0, seq1 = 0;
        surface_t pub = guest_present_peek(&seq0);
        if (!pub.pixels) { con_putline("shot: no guest surface yet"); return; }
        w = pub.used.w ? pub.used.w : pub.w;
        h = pub.used.h ? pub.used.h : pub.h;
        UINT32 ox = pub.used.w ? pub.used.x : 0;
        UINT32 oy = pub.used.h ? pub.used.y : 0;
        if (!w || !h) { con_putline("shot: empty surface"); return; }
        UINTN need = (UINTN)w * h;
        if (need > frame_cap) {
            UINT32 *nf = realloc(frame, need * sizeof(UINT32));
            if (!nf) { con_putline("shot: out of memory"); return; }
            frame = nf; frame_cap = need;
        }
        for (UINT32 y = 0; y < h; y++)
            __builtin_memcpy(frame + (UINTN)y * w,
                             pub.pixels + (UINTN)(oy + y) * pub.stride + ox,
                             (UINTN)w * sizeof(UINT32));
        (void)guest_present_peek(&seq1);
        if (seq1 == seq0 || tries >= 7) break;   /* 7 = 발행자 폭주 — 최신본 */
    }

    static UINT32 idx;                       /* monotonic per boot */
    char path[24], *p = cat_str(path, "/CSHOT");
    *p++ = (char)('0' + (idx / 100) % 10);
    *p++ = (char)('0' + (idx / 10)  % 10);
    *p++ = (char)('0' +  idx        % 10);
    p = cat_str(p, ".PPM"); *p = 0;

    meta_file_t *f = 0;
    if (EFI_ERROR(meta_open(path, META_MODE_WRITE, &f)) || !f) {
        con_putline("shot: META open failed (mounted?)");
        return;
    }

    char hdr[32], *hp = cat_str(hdr, "P6\n");
    hp = cat_dec(hp, w); *hp++ = ' ';
    hp = cat_dec(hp, h); *hp++ = '\n';
    hp = cat_str(hp, "255\n");
    BOOLEAN ok = !EFI_ERROR(meta_write(f, hdr, (UINTN)(hp - hdr)));

    static UINT8 row[3 * 2048];              /* one scanline, 32bpp→24bpp */
    for (UINT32 y = 0; y < h && ok; y++) {
        const UINT32 *src = frame + (UINTN)y * w;
        UINT32 rb = 0;
        for (UINT32 x = 0; x < w && rb + 3 <= sizeof(row); x++) {
            UINT32 c = src[x];
            row[rb++] = (UINT8)((c >> 16) & 0xff);   /* R */
            row[rb++] = (UINT8)((c >>  8) & 0xff);   /* G */
            row[rb++] = (UINT8)( c        & 0xff);   /* B */
        }
        if (EFI_ERROR(meta_write(f, row, rb))) ok = FALSE;
    }
    meta_close(f);

    if (ok) {
        char msg[32], *mp = cat_str(msg, "shot: wrote ");
        mp = cat_str(mp, path); *mp = 0;
        con_putline(msg);
        idx++;

        /* Comprehensive geometry dump — correlated with this PPM (guest is
         * paused, so regs/VRAM are frozen).  Groups A-F + DRM/SDL host values
         * go to the serial ring, then flush the whole ring to /HOSTLOG.TXT so a
         * single bare-metal shot yields the full VGA/VBE geometry chain.  Diff
         * HOSTLOG.TXT against a known-good run to locate the divergent layer. */
        vga_geom_dump(path);                 /* A-E core (guest + surface + fb) */
        host_display_dump_geometry(path);    /* E-drm/E-sdl host-display extras */
        postfx_dump_geometry(&guest_surface);/* F postfx policy + dst rect      */
        con_putline(EFI_ERROR(meta_log_flush())
                    ? "shot: geom dumped (HOSTLOG.TXT flush FAILED)"
                    : "shot: geom -> /HOSTLOG.TXT");
    } else {
        con_putline("shot: write error");
    }
}

static void con_execute(void)
{
    /* 입력 echo — CON_IN 소스로 태그(콘솔에서 노란색) */
    char echo[CON_INMAX + 4]; echo[0]='>'; echo[1]=' ';
    UINT32 i=0; for (; i<con.inlen; i++) echo[i+2]=con.in[i]; echo[i+2]=0;
    serial_print_src(LOG_SRC_CON_IN, echo);
    serial_print_src(LOG_SRC_CON_IN, "\n");

    /* tokenize 는 in 을 변형하므로 사본 사용 (echo 후) */
    char work[CON_INMAX + 1];
    for (i=0; i<=con.inlen; i++) work[i]=con.in[i];
    char *tok[8];
    UINT32 n = tokenize(work, tok, 8);
    if (n == 0) return;

    if      (s_ieq(tok[0], "help") || s_eq(tok[0], "?"))               cmd_help();
    else if (s_ieq(tok[0], "log")  || s_ieq(tok[0], "log-class"))      cmd_log(n, tok);
    else if (s_ieq(tok[0], "echo"))                                    cmd_echo(n >= 2 ? tok[1] : "");
    else if (s_ieq(tok[0], "regs") || s_ieq(tok[0], "r"))              cmd_regs();
    else if (s_ieq(tok[0], "mem")  || s_ieq(tok[0], "d"))              cmd_mem(n, tok);
    else if (s_ieq(tok[0], "lin"))                                     cmd_lin(n, tok);
    else if (s_ieq(tok[0], "poke") || s_ieq(tok[0], "m"))              cmd_poke(n, tok);
    else if (s_ieq(tok[0], "out"))                                     cmd_out(n, tok);
    else if (s_ieq(tok[0], "inb"))                                     cmd_inb(n, tok);
    else if (s_ieq(tok[0], "setreg")|| s_ieq(tok[0], "s"))             cmd_setreg(n, tok);
    else if (s_ieq(tok[0], "snap"))                                    cmd_snap();
    else if (s_ieq(tok[0], "load"))                                    cmd_load(n, tok);
    else if (s_ieq(tok[0], "autoflush"))                               cmd_autoflush(n, tok);
    else if (s_ieq(tok[0], "keysnap"))                                 cmd_keysnap(n, tok);
    else if (s_ieq(tok[0], "srt"))                                     cmd_srt();
    else if (s_ieq(tok[0], "i8042")|| s_ieq(tok[0], "k"))             cmd_i8042(n, tok);
    else if (s_ieq(tok[0], "ff") || s_ieq(tok[0], "fastforward"))     cmd_ff(n, tok);
    else if (s_ieq(tok[0], "engine"))                                  cmd_engine(n, tok);
    else if (s_ieq(tok[0], "hist"))                                    cmd_hist(n, tok);
    else if (s_ieq(tok[0], "rec"))                                     cmd_rec(n, tok);
    else if (s_ieq(tok[0], "mg"))                                      cmd_mg(n, tok);
    else if (s_ieq(tok[0], "drag"))                                    cmd_drag(n, tok);
    else if (s_ieq(tok[0], "blkdump")|| s_ieq(tok[0], "b"))           cmd_blkdump();
    else if (s_ieq(tok[0], "shot"))                                   cmd_shot();
    else if (s_ieq(tok[0], "cont") || s_ieq(tok[0], "c") || s_ieq(tok[0], "continue") || s_ieq(tok[0], "resume"))
                                                                       con.exit_req = TRUE;
    else                                                               con_putline("unknown command (help)");
}

/* ================================================================== */
/* 스캔코드 → ASCII (ui_memview 의 테이블과 동일)                       */
/* ================================================================== */

static char con_sc_to_ascii(UINT16 key)
{
    if (KBD_KEY_IS_E0(key) || key == KBD_KEY_PAUSE) return 0;
    UINT8 sc = (UINT8)(key & 0xFF);
    BOOLEAN shift = kbd_dev_is_pressed(0x2A) || kbd_dev_is_pressed(0x36);
    static const char d_lo[] = "1234567890", d_up[] = "!@#$%^&*()";
    if (sc >= 0x02 && sc <= 0x0B) return shift ? d_up[sc-0x02] : d_lo[sc-0x02];
    if (sc == 0x0C) return shift ? '_' : '-';
    if (sc == 0x0D) return shift ? '+' : '=';
    static const char r1_lo[] = "qwertyuiop", r1_up[] = "QWERTYUIOP";
    if (sc >= 0x10 && sc <= 0x19) return shift ? r1_up[sc-0x10] : r1_lo[sc-0x10];
    if (sc == 0x1A) return shift ? '{' : '[';
    if (sc == 0x1B) return shift ? '}' : ']';
    static const char r2_lo[] = "asdfghjkl", r2_up[] = "ASDFGHJKL";
    if (sc >= 0x1E && sc <= 0x26) return shift ? r2_up[sc-0x1E] : r2_lo[sc-0x1E];
    if (sc == 0x27) return shift ? ':' : ';';
    if (sc == 0x28) return shift ? '"' : '\'';
    if (sc == 0x2B) return shift ? '|' : '\\';
    static const char r3_lo[] = "zxcvbnm", r3_up[] = "ZXCVBNM";
    if (sc >= 0x2C && sc <= 0x32) return shift ? r3_up[sc-0x2C] : r3_lo[sc-0x2C];
    if (sc == 0x33) return shift ? '<' : ',';
    if (sc == 0x34) return shift ? '>' : '.';
    if (sc == 0x35) return shift ? '?' : '/';
    if (sc == 0x39) return ' ';
    return 0;
}

/* ================================================================== */
/* Public — enter / leave / key / escape / exit / render              */
/* ================================================================== */

void ui_console_enter(void)
{
    con.inlen = 0; con.in[0] = 0;
    con.exit_req = FALSE;
    con.active = TRUE;
    con.hpos = con.hn;
    logcon_prompt_set(TRUE, "");
    logscreen_open();
    con_putline("OS Adapter debug console.  type 'help'.  'cont' to resume.  PgUp / PgDn = scroll, Up = last command.");
}

void ui_console_leave(void)
{
    con.active = FALSE;
    logscreen_close();
    ui_console_idle_prompt();
}

/* Without the keyboard the prompt row says how to get it (the spare log monitors show it all the time). */
void ui_console_idle_prompt(void)
{
    hotkey_binding_t b = setup_cfg_hotkey(setup_cfg_get(), HOTKEY_ACTION_OPEN_CONSOLE);
    char key[48], t[64];
    if (!b.key) { logcon_prompt_set(FALSE, ""); return; }
    hotkey_format_display(&b, key, sizeof key);
    snprintf(t, sizeof t, "%s", key);
    logcon_prompt_set(FALSE, t);
}

static void con_set_line(const char *t)
{
    con.inlen = 0;
    while (t[con.inlen] && con.inlen < CON_INMAX) { con.in[con.inlen] = t[con.inlen]; con.inlen++; }
    con.in[con.inlen] = 0;
}

/* the line about to run, for Up / Down (not twice in a row) */
static void con_remember(void)
{
    if (con.inlen && !(con.hn && s_eq(con.hist[(con.hn - 1) % CON_HIST], con.in)))
        memcpy(con.hist[con.hn++ % CON_HIST], con.in, sizeof con.in);
    con.hpos = con.hn;
}

void ui_console_handle_key(UINT16 key, BOOLEAN down)
{
    if (!down) return;
    UINT8 sc = (UINT8)(key & 0xFF);
    if (KBD_KEY_IS_E0(key)) {
        switch (sc) {
        case 0x49: logscreen_scroll(1);  return;                                    /* PgUp */
        case 0x51: logscreen_scroll(-1); return;                                    /* PgDn */
        case 0x4F: logscreen_live();     return;                                    /* End */
        case 0x48:                                                                  /* Up */
            if (con.hpos > 0 && con.hpos + CON_HIST > con.hn) con_set_line(con.hist[--con.hpos % CON_HIST]);
            return;
        case 0x50:                                                                  /* Down */
            if (con.hpos < con.hn) con.hpos++;
            con_set_line(con.hpos < con.hn ? con.hist[con.hpos % CON_HIST] : "");
            return;
        }
    }
    if (!KBD_KEY_IS_E0(key)) {
        if (sc == 0x0E) {                         /* Backspace */
            if (con.inlen > 0) { con.inlen--; con.in[con.inlen] = 0; }
            return;
        }
        if (sc == 0x1C) {                         /* Enter — 실행 */
            logscreen_live();
            con_remember();
            con_execute();
            con.inlen = 0; con.in[0] = 0;
            return;
        }
    }
    char a = con_sc_to_ascii(key);
    if (a && con.inlen < CON_INMAX) { con.in[con.inlen++] = a; con.in[con.inlen] = 0; }
}

/* Esc: 콘솔 종료 신호(FALSE = ui.c 가 leave 진행).  내부 모달 없으니 항상 FALSE. */
BOOLEAN ui_console_handle_escape(void) { return FALSE; }

BOOLEAN ui_console_consume_exit_request(void)
{
    if (con.exit_req) { con.exit_req = FALSE; return TRUE; }
    return FALSE;
}

/* The screen is the log's (render/logscreen.h · render/logcon.h); the console only owns the prompt row. */
void ui_console_tick(void)
{
    if (con.active) logcon_prompt_set(TRUE, con.in);
}
