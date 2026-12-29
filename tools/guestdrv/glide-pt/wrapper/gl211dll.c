/*
 * QEMU 3Dfx Glide Pass-Through
 * Guest wrapper DLL - GLIDE.DLL (Glide 2.1.1 — Voodoo 1 era games: Pandemonium …)
 *
 * OS Adapter fork (X2 G4 · docs/device/SPEC-GLIDE-PT.md) of kjliew/qemu-3dfx 4776869 wrappers/3dfx/src/gl211dll.c
 * (GPL-2.0-or-later, as qemu-3dfx).  Changed, marked «OSA» — the same changes as glidedll.c (GLIDE2X.DLL):
 *   · the device is an IVSHMEM PCI function found and mapped by OSAPT.VXD / osapt.sys — not fixed physical
 *     addresses through FXMEMMAP.VXD; the regions are SPEC §2 offsets inside its BAR2;
 *   · the four MMIO registers (0xFC0 · 0xFBC · 0xFB8 · 0xFB0) are one mailbox + the BAR0 doorbell (pt_call, SPEC §3);
 *   · the protocol version in the BAR2 header is checked instead of the commit stamp.
 * The host runs it on its Glide 2 library with qemu-3dfx's «emulate API 2.11» (glidept_exec.c 0xa0211 · emu211).
 */
#include <windows.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <stdarg.h>
#include <fcntl.h>
#include <time.h>

#include "fxlib.h"
#include "g2xfuncs.h"
#include "szgrdata.h"

#define INLINE inline
#define PT_CALL __stdcall
#define COMPACT __attribute__((optimize("Os")))
#define COMPACT_FRAME COMPACT \
    __attribute__((target("no-sse2"))) \
    __attribute__((optimize("-fno-omit-frame-pointer")))
#define LOG_FNAME "C:\\WRAPFX32.LOG"
//#define DEBUG_FXSTUB

#ifdef DEBUG_FXSTUB
static FILE *logfp;
#define DPRINTF(fmt, ...) \
    do {time_t curr = time(NULL); fprintf(logfp, "%s ", ctime(&curr)); \
	fprintf(logfp, "fxwrap: " fmt , ## __VA_ARGS__); } while(0)
#else
#define DPRINTF(fmt, ...)
#endif

#define GLIDEVER 0x211
#define GLIDEPT_MM_BASE 0xfbdff000
#define PUSH_F3DF 1
#define MAX_3DF 256*1024
#define MAX_GUTEX 0x1000

typedef struct {
    uint32_t small;
    uint32_t large;
    uint32_t aspect;
    uint32_t format;
    void* data;
} wrTexInfo;

typedef struct {
    uint32_t small;
    uint32_t large;
    uint32_t aspect;
    uint32_t format;
    uint32_t oddEven;
    uint32_t mmid;
} guTexInfo;

typedef struct {
    uint32_t width, height;
    uint32_t small, large;
    uint32_t aspect;
    uint32_t format;
} wr3dfHeader;

typedef struct {
    uint8_t header[SIZE_GU3DFHEADER];
    uint8_t table[SIZE_GUTEXTABLE];
    void *data;
    uint32_t mem_required;
} wr3dfInfo;

static volatile uint32_t *ptm;

static uint32_t *pt;
static uint32_t *lfb;
static uint32_t *m3df;
static uint32_t *mfifo;
static uint32_t *mdata;
static uint32_t *vgLfb;

/* ---- OSA: SPEC-GLIDE-PT §2 · §3 ---- */
#define OSA_PROTO        1
#define OSA_OFF_FIFO     0x0100000
#define OSA_OFF_LFB      0x0400000
#define OSA_OFF_SHLFB    0x0600000
#define OSA_OFF_MBUFO    0x1000000
#define OSA_BAR2_MIN     0x3000000
enum { OSA_OP_WRITE_READ = 1, OSA_OP_READ = 2 };
static volatile uint32_t *osaHdr;      /* BAR2 header page */
static volatile uint32_t *osaReg;      /* BAR0 registers */
static uint32_t osaRet;                /* the last 0xFC0 call's value (`*pt0` read) */
#define H_MAGIC0   (0x000 >> 2)
#define H_MAGIC1   (0x004 >> 2)
#define H_PROTO    (0x008 >> 2)
#define H_PEER     (0x00C >> 2)
#define H_FLAGS    (0x010 >> 2)
#define H_SEQ      (0x100 >> 2)
#define H_OP       (0x104 >> 2)
#define H_REG      (0x108 >> 2)
#define H_VAL      (0x10C >> 2)
#define H_RET      (0x110 >> 2)
#define H_DONE     (0x114 >> 2)
static uint32_t pt_call(uint32_t op, uint32_t reg, uint32_t val)
{
    uint32_t seq = osaHdr[H_SEQ] + 1, n = 0;
    osaHdr[H_OP] = op; osaHdr[H_REG] = reg; osaHdr[H_VAL] = val;
    __asm__ __volatile__("" ::: "memory");
    osaHdr[H_SEQ] = seq;
    osaReg[3] = osaHdr[H_PEER] << 16;                  /* BAR0 Doorbell — peer · vector 0 */
    while (osaHdr[H_DONE] != seq) {                    /* INLINE hosts are done already */
        if (++n < 2000) __asm__ __volatile__("pause");
        else Sleep(0);
    }
    return osaHdr[H_RET];
}
/* why the DLL refused to load — GLIDEPT.LOG next to the program (a Glide game shows only «no 3D card») */
static void osaLog(const char *fmt, ...)
{
    char buf[256]; va_list ap; FILE *f;
    va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    if ((f = fopen("GLIDEPT.LOG", "a"))) { fprintf(f, "%s\n", buf); fclose(f); }
}
static INLINE void pt_wr(uint32_t FEnum) { osaRet = pt_call(OSA_OP_WRITE_READ, 0xFC0, FEnum); }
static INLINE uint32_t pt_rd(void) { return osaRet; }
static INLINE uint32_t pt_reg_rd(uint32_t reg) { return pt_call(OSA_OP_READ, reg, 0); }
static INLINE uint32_t pt_reg_wr(uint32_t reg, uint32_t val) { return pt_call(OSA_OP_WRITE_READ, reg, val); }
/* §vbl */
#define OSA_VBL_TICK()  GetTickCount()
#define OSA_VBL_200MS   200
#define OSA_VBL_PAUSE   Sleep(0)
#include "osa_vbl.h"
/* ---- end OSA ---- */

static uint8_t *osaMapR0, *osaMapB2;                 /* OSA — the two views, for NT's unmap */
static void FiniGlidePTMMBase(PDRVFUNC pDrv)
{
    /* OSA — OSAPT.VXD keeps its shared-arena windows for the session · osapt.sys's views are this process's:
     * take them down, or every unload/reload of the DLL (a game's video restart) leaks 64 MB of address space */
    if (!osaIsNT()) return;
    if (osaMapR0) pDrv->UnmapLinear((FxU32)osaMapR0, PAGE_SIZE);
    if (osaMapB2) pDrv->UnmapLinear((FxU32)osaMapB2, 0);
    osaMapR0 = osaMapB2 = 0;
}
static int InitGlidePTMMBase(PDRVFUNC pDrv)
{
#define MAPMEM(x,paddr,len) \
    do { unsigned long vaddr, valen = len; \
        x = pDrv->MapLinear(0, paddr, &vaddr, &valen)? (void *)vaddr:0; } while(0)
    /* OSA — the IVSHMEM function OSAPT.VXD finds (SPEC §6) */
    uint32_t bar[6] = { 0, 0, 0, 0, 0, 0 };
    uint8_t *b2 = 0;
    if (!osaptFind(bar) || bar[2] < OSA_BAR2_MIN) {
        osaLog("OSAPT find failed: seen %u, bar0 0x%x, bar2 0x%x, cmd 0x%x, size 0x%x, word 0x%x (err %lu)",
               bar[0], bar[1], bar[2], bar[3], bar[4], bar[5], GetLastError());
        return 1;
    }
    uint8_t *r0 = 0;
    MAPMEM(r0, bar[0] & ~0xFFFU, PAGE_SIZE);           /* BAR0 is 256 bytes — the page holding it */
    MAPMEM(b2, bar[1], bar[2]);
    osaMapR0 = r0; osaMapB2 = b2;
    if (!r0 || !b2) {
        osaLog("OSAPT map failed (bar0 0x%x, bar2 0x%x size 0x%x)", bar[0], bar[1], bar[2]);
        return 1;
    }
    osaReg = (volatile uint32_t *)(r0 + (bar[0] & 0xFFFU));
    osaHdr = (volatile uint32_t *)b2;
    if (osaHdr[H_MAGIC0] != 0x4741534FU || osaHdr[H_MAGIC1] != 0x4544494CU || osaHdr[H_PROTO] != OSA_PROTO) {
        osaLog("not a Glide pass-through device or protocol %u (want %u)", osaHdr[H_PROTO], OSA_PROTO);
        osaHdr = 0;
        return 1;
    }
    ptm   = (volatile uint32_t *)b2;      /* only a «mapped» marker now — the registers are the mailbox */
    mfifo = (uint32_t *)(b2 + OSA_OFF_FIFO);
    lfb   = (uint32_t *)(b2 + OSA_OFF_LFB);
    vgLfb = (uint32_t *)(b2 + OSA_OFF_SHLFB);
    mdata = &mfifo[MAX_FIFO];
    pt = &mfifo[1];
    /* OSA — is another process using it?  9x: the shared arena gives every process the same address, so the owner's
     * address in pt[0] equals ours.  NT: each process has its own view — pt[0] holds the owner's process id (top bit
     * set) and counts while that process lives (a crashed owner does not lock the device out) */
    uint32_t mark = osaIsNT() ? (0x80000000U | GetCurrentProcessId()) : (uint32_t)(ptm + (0xFC0U >> 2));
    if (!osaIsNT() && mfifo[1] == mark)
        return 1;
    if (osaIsNT() && (mfifo[1] & 0x80000000U) && mfifo[1] != mark) {
        HANDLE ph = OpenProcess(SYNCHRONIZE, FALSE, mfifo[1] & 0x7FFFFFFFU);
        int alive = ph && WaitForSingleObject(ph, 0) == WAIT_TIMEOUT;
        if (ph) CloseHandle(ph);
        if (alive)
            return 1;
        mdata[1] = 0;                                  /* the owner died holding it: its count goes with it */
    }
    mfifo[0] = FIRST_FIFO;
    mdata[0] = ALIGNED(1) >> 2;
    pt[0] = mark;
    m3df = &mfifo[(GRSHM_SIZE - MAX_3DF) >> 2];

    return 0;
}

static INLINE void forcedPageIn(const uint32_t addr, const uint32_t size, const char *func)
{
    int i;
    uint32_t *start = (uint32_t *)(addr & ~(PAGE_SIZE - 1));
    uint32_t cnt = (((addr + size) & ~(PAGE_SIZE - 1)) - (addr & ~(PAGE_SIZE - 1))) / PAGE_SIZE;

    //DPRINTF("%s forced paging addr 0x%08x len 0x%lx\n", func, addr, size);
    for (i = 0; i < cnt; i++) {
	*(volatile uint32_t *)start;
	start += (PAGE_SIZE >> 2);
    }
    *(volatile uint32_t *)start;
}

static INLINE void fifoAddEntry(uint32_t *pt, int FEnum, int numArgs)
{
    int i, j;

    j = mfifo[0];
    mfifo[j++] = FEnum;
    for (i = 0; i < numArgs; i++)
        mfifo[j++] = pt[i];
    mfifo[0] = j;
}

static INLINE void fifoAddData(int nArg, uint32_t argData, int cbData)
{
    uint32_t *data = (uint32_t *)argData;
    uint32_t numData = (cbData & 0x03)? ((cbData >> 2) + 1):(cbData >> 2);

    int j = mdata[0];
    mdata[0] = ((j + numData) & 0x01)? (j + numData + 1):(j + numData);
    pt[nArg] = (nArg)? argData:pt[nArg];
    memcpy(&mdata[j], data, (numData << 2));
}

static INLINE void fifoOutData(int offs, uint32_t darg, int cbData)
{
    uint32_t *src = &mfifo[(GRSHM_SIZE - PAGE_SIZE + offs) >> 2];
    uint32_t *dst = (uint32_t *)darg;
    uint32_t numData = (cbData & 0x03)? ((cbData >> 2) + 1):(cbData >> 2);

    memcpy(dst, src, (numData << 2));
}

uint32_t PT_CALL grTexTextureMemRequired(uint32_t arg0, uint32_t arg1);
static guTexInfo guTex[MAX_GUTEX];
static int guTexNum;
static void guTexReset(void)
{
    int i;
    for (i = 0; i < MAX_GUTEX; i++)
        guTex[i].mmid = -1;
    guTexNum = 0;
}

static uint32_t guTexRecord(const uint32_t mmid, const uint32_t oddEven, 
        const uint32_t small, const uint32_t large, const uint32_t aspect, const uint32_t format)
{
    uint32_t retval = mmid;

    if (guTexNum < MAX_GUTEX) {
        guTex[guTexNum].mmid = mmid;
        guTex[guTexNum].oddEven = oddEven;
        guTex[guTexNum].small = small;
        guTex[guTexNum].large = large;
        guTex[guTexNum].aspect = aspect;
        guTex[guTexNum].format = format;
        guTexNum++;
    }
    else retval = -1;

    return retval;
}

static uint32_t guTexSize(const uint32_t mmid, const int lodLevel)
{
    int i;
    wrTexInfo texInfo;
    uint32_t oddEven, texBytes = 0;

    for (i = 0; i < guTexNum; i++) {
        if (mmid == guTex[i].mmid) {
            texInfo.small = guTex[i].small;
            texInfo.large = guTex[i].large;
            texInfo.aspect = guTex[i].aspect;
            texInfo.format = guTex[i].format;
            oddEven = GR_MIPMAPLEVELMASK_BOTH;
            if ((lodLevel < 0x00) || (lodLevel > 0x08)) { }
            else {
                texInfo.small = lodLevel;
                texInfo.large = lodLevel;
            }
            texBytes = grTexTextureMemRequired(oddEven, (uint32_t)&texInfo);
            break;
        }
    }
    return texBytes;
}

static uint32_t texTableValid(uint32_t format)
{
    switch(format) {
        case 1:  /*GR_TEXFMT_YIQ_422*/
        case 5:  /*GR_TEXFMT_P_8*/
        case 9:  /*GR_TEXFMT_AYIQ_8422*/
        case 14: /*GR_TEXFMT_AP_88*/
            return 1;
    }
    return 0;
}

static int grGlidePresent;
static int grGlideWnd;
char *basename(const char *name);

#define FIFO_EN 1
#define FIFO_GRFUNC(_func,_nargs) \
    if (FIFO_EN && ((mfifo[0] + (_nargs + 1)) < MAX_FIFO) && (mdata[0] < MAX_DATA))  \
        fifoAddEntry(&pt[1], _func, _nargs); \
    else pt_wr(_func) \

/* OSA §glide-gamma — the stock Glide's picture brightness.  The real DLL sets a gamma when it opens the screen and
 * honours the gamma environment variables (Quake 2 tells a Voodoo its vid_gamma only through SST_GAMMA ·
 * SSTV2_GAMMA); OpenGLide opens linear (1.0) and reads no environment, so every pass-through picture came out darker
 * than the card's (G4 picture comparison 12-04: Q2 demo1 on 86Box / our Voodoo 1 = PT^(1/1.6)).
 * Read with GetEnvironmentVariable at the call: a game's putenv reaches the process environment. */
static float osaEnvGamma(const char *name)
{
    char b[32];
    DWORD n = GetEnvironmentVariableA(name, b, sizeof b);
    float g;
    if (!n || n >= sizeof b) return 0.f;
    g = (float)atof(b);
    return g > 0.f ? g : 0.f;
}



/* Start - generated by wrapper_genfuncs */

void PT_CALL grAADrawLine(uint32_t arg0, uint32_t arg1) {
    fifoAddData(1, arg0, SIZE_GRVERTEX);
    fifoAddData(2, arg1, SIZE_GRVERTEX);
    FIFO_GRFUNC(FEnum_grAADrawLine, 2);
}
void PT_CALL grAADrawPoint(uint32_t arg0) {
    fifoAddData(1, arg0, SIZE_GRVERTEX);
    FIFO_GRFUNC(FEnum_grAADrawPoint, 1);
}
void PT_CALL grAADrawPolygon(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    int i, *ilist = (int *)arg1;
    fifoAddData(0, arg1, arg0 * sizeof(int));
    for (i = 0; i < arg0; i++)
        fifoAddData(0, (arg2 + (ilist[i] * SIZE_GRVERTEX)), SIZE_GRVERTEX);
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    FIFO_GRFUNC(FEnum_grAADrawPolygon, 3);
}
void PT_CALL grAADrawPolygonVertexList(uint32_t arg0, uint32_t arg1) {
    fifoAddData(0, arg1, arg0 * SIZE_GRVERTEX);
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_grAADrawPolygonVertexList, 2);
}
void PT_CALL grAADrawTriangle(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5) {
    fifoAddData(1, arg0, SIZE_GRVERTEX);
    fifoAddData(2, arg1, SIZE_GRVERTEX);
    fifoAddData(3, arg2, SIZE_GRVERTEX);
    pt[4] = arg3; pt[5] = arg4; pt[6] = arg5; 
    FIFO_GRFUNC(FEnum_grAADrawTriangle, 6);
}
void PT_CALL grAlphaBlendFunction(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; 
    FIFO_GRFUNC(FEnum_grAlphaBlendFunction, 4);
}
void PT_CALL grAlphaCombine(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; 
    FIFO_GRFUNC(FEnum_grAlphaCombine, 5);
}
void PT_CALL grAlphaControlsITRGBLighting(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grAlphaControlsITRGBLighting, 1);
}
void PT_CALL grAlphaTestFunction(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grAlphaTestFunction, 1);
}
void PT_CALL grAlphaTestReferenceValue(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grAlphaTestReferenceValue, 1);
}
void PT_CALL grBufferClear(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    FIFO_GRFUNC(FEnum_grBufferClear, 3);
}
uint32_t PT_CALL grBufferNumPending(void) {
    
    pt_wr(FEnum_grBufferNumPending);
    return pt_rd();
}
void PT_CALL grBufferSwap(uint32_t arg0) {
    uint32_t ret;
    int vbl = osaVblWait(arg0);          /* OSA §vbl */
    pt[1] = arg0; 
    pt_wr(FEnum_grBufferSwap);
    ret = pt_rd();
    if (vbl) {
        osaVblOff = (arg0 && !ret);      /* 0xFE = the host kept the interval */
        if (ret == 0xFEU) ret = 0;
    }
    if (ret) {
        static uint32_t nexttick;
        while (GetTickCount() < nexttick)
            Sleep(0);
        nexttick = GetTickCount();
        while (nexttick >= (UINT32_MAX - (1000 / ret)))
            nexttick = GetTickCount();
        nexttick += (1000 / ret);
    }
}
void PT_CALL grChromakeyMode(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grChromakeyMode, 1);
}
void PT_CALL grChromakeyValue(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grChromakeyValue, 1);
}
void PT_CALL grClipWindow(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; 
    FIFO_GRFUNC(FEnum_grClipWindow, 4);
}
void PT_CALL grColorCombine(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; 
    FIFO_GRFUNC(FEnum_grColorCombine, 5);
}
void PT_CALL grColorMask(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_grColorMask, 2);
}
void PT_CALL grConstantColorValue4(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; 
    FIFO_GRFUNC(FEnum_grConstantColorValue4, 4);
}
void PT_CALL grConstantColorValue(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grConstantColorValue, 1);
}
void PT_CALL grCullMode(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grCullMode, 1);
}
void PT_CALL grDepthBiasLevel(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grDepthBiasLevel, 1);
}
void PT_CALL grDepthBufferFunction(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grDepthBufferFunction, 1);
}
void PT_CALL grDepthBufferMode(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grDepthBufferMode, 1);
}
void PT_CALL grDepthMask(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grDepthMask, 1);
}
void PT_CALL grDisableAllEffects(void) {
    
    FIFO_GRFUNC(FEnum_grDisableAllEffects, 0);
}
void PT_CALL grDitherMode(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grDitherMode, 1);
}
void PT_CALL grDrawLine(uint32_t arg0, uint32_t arg1) {
    fifoAddData(1, arg0, SIZE_GRVERTEX);
    fifoAddData(2, arg1, SIZE_GRVERTEX);
    FIFO_GRFUNC(FEnum_grDrawLine, 2);
}
void PT_CALL grDrawPlanarPolygon(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    int i, *ilist = (int *)arg1;
    fifoAddData(0, arg1, arg0 * sizeof(int));
    for (i = 0; i < arg0; i++)
        fifoAddData(0, (arg2 + (ilist[i] * SIZE_GRVERTEX)), SIZE_GRVERTEX);
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    FIFO_GRFUNC(FEnum_grDrawPlanarPolygon, 3);
}
void PT_CALL grDrawPlanarPolygonVertexList(uint32_t arg0, uint32_t arg1) {
    fifoAddData(0, arg1, arg0 * SIZE_GRVERTEX);
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_grDrawPlanarPolygonVertexList, 2);
}
void PT_CALL grDrawPoint(uint32_t arg0) {
    fifoAddData(1, arg0, SIZE_GRVERTEX);
    FIFO_GRFUNC(FEnum_grDrawPoint, 1);
}
void PT_CALL grDrawPolygon(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    int i, *ilist = (int *)arg1;
    fifoAddData(0, arg1, arg0 * sizeof(int));
    for (i = 0; i < arg0; i++)
        fifoAddData(0, (arg2 + (ilist[i] * SIZE_GRVERTEX)), SIZE_GRVERTEX);
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    FIFO_GRFUNC(FEnum_grDrawPolygon, 3);
}
void PT_CALL grDrawPolygonVertexList(uint32_t arg0, uint32_t arg1) {
    fifoAddData(0, arg1, arg0 * SIZE_GRVERTEX);
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_grDrawPolygonVertexList, 2);
}
void PT_CALL grDrawTriangle(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    fifoAddData(1, arg0, SIZE_GRVERTEX);
    fifoAddData(2, arg1, SIZE_GRVERTEX);
    fifoAddData(3, arg2, SIZE_GRVERTEX);
    FIFO_GRFUNC(FEnum_grDrawTriangle, 3);
}
void PT_CALL grErrorSetCallback(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grErrorSetCallback);
}
void PT_CALL grFogColorValue(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grFogColorValue, 1);
}
void PT_CALL grFogMode(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grFogMode, 1);
}
void PT_CALL grFogTable(uint32_t arg0) {
    uint32_t n = 64;
    fifoAddData(0, (uint32_t)&n, sizeof(uint32_t));
    fifoAddData(0, arg0, n * sizeof(uint8_t));
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grFogTable, 1);
}
void PT_CALL grGammaCorrectionValue(uint32_t arg0) {
    float e = osaEnvGamma("SST_GAMMA");   /* OSA §glide-gamma — SST1: the variable overrides the program (initvg/gamma.c) */
    if (e > 0.f) memcpy(&arg0, &e, sizeof arg0);
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grGammaCorrectionValue, 1);
}
void PT_CALL grGlideGetState(uint32_t arg0) {
    pt[1] = arg0;
    pt_wr(FEnum_grGlideGetState);
}
void PT_CALL grGlideGetVersion(uint32_t arg0) {
  /*  pt[1] = arg0; */
    pt_wr(FEnum_grGlideGetVersion);
    fifoOutData(0, arg0, sizeof(char[80]));
}
void PT_CALL COMPACT_FRAME
grGlideInit(void) {

    int fd;
    uint32_t len, *ptVer, *rsp, ret;
    asm volatile("lea 0x04(%%ebp), %0;":"=rm"(rsp));
    ret = rsp[0];
    HookTimeGetTime(ret);
    /* OSA — select this DLL's Glide API on the host.  Two Glide DLLs can be attached at once — a Voodoo 2 driver's
     * property page probes glide3x.dll while a game runs glide.dll — and the second to attach found the device «open
     * already» and never told the host its version: its calls ran on the other API (a 2.1.1 grSstOpen on the Glide 3
     * table).  The host serves one API at a time and switches while no window is open. */
    pt_reg_wr(0xFBC, (0xA0UL << 12) | GLIDEVER);
    fd = open("glide.cfg", O_BINARY | O_RDONLY);
    if (fd > 0) {
        len = lseek(fd, 0, SEEK_END);
        lseek(fd, 0, SEEK_SET);
        if (len > (MAX_3DF - ALIGNED(1)))
            len = (MAX_3DF - ALIGNED(1));
        read(fd, &m3df[ALIGNED(1) >> 2], len);
        close(fd);
        m3df[0] = len;
        pt_reg_wr(0xFB0, MAX_3DF);
    }
    ptVer = &mfifo[(GRSHM_SIZE - PAGE_SIZE) >> 2];
    memcpy(ptVer, buildstr, sizeof(buildstr));
    pt_wr(FEnum_grGlideInit);
    guTexReset();
    grGlideWnd = 0;
    grGlidePresent = 1;
}
void PT_CALL grGlideSetState(uint32_t arg0) {
    pt[1] = arg0;
    pt_wr(FEnum_grGlideSetState);
}
void PT_CALL grGlideShamelessPlug(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grGlideShamelessPlug);
}
void PT_CALL grGlideShutdown(void) {
    
    pt_wr(FEnum_grGlideShutdown);
    grGlidePresent = 0;
    HookEntryHook(0, 0);
}
void PT_CALL grHints(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_grHints, 2);
}
void PT_CALL grLfbConstantAlpha(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grLfbConstantAlpha, 1);
}
void PT_CALL grLfbConstantDepth(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grLfbConstantDepth, 1);
}
void PT_CALL grLfbWriteColorFormat(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grLfbWriteColorFormat);
}
void PT_CALL grLfbWriteColorSwizzle(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    pt_wr(FEnum_grLfbWriteColorSwizzle);
}
void PT_CALL grRenderBuffer(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_grRenderBuffer, 1);
}
void PT_CALL grResetTriStats(void) {
    
    pt_wr(FEnum_grResetTriStats);
}
void PT_CALL grSstConfigPipeline(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    pt_wr(FEnum_grSstConfigPipeline);
}
void PT_CALL grSstIdle(void) {
    
    pt_wr(FEnum_grSstIdle);
}
uint32_t PT_CALL grSstIsBusy(void) {
    
    pt_wr(FEnum_grSstIsBusy);
    return pt_rd();
}
void PT_CALL grSstOrigin(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grSstOrigin);
}
void PT_CALL grSstPerfStats(uint32_t arg0) {
    fifoAddData(1, arg0, SIZE_GRSSTPERFSTATS);
    pt_wr(FEnum_grSstPerfStats);
    fifoOutData(0, arg0, SIZE_GRSSTPERFSTATS);
}
uint32_t PT_CALL grSstQueryBoards(uint32_t arg0) {
    int ret = 0;
    fifoAddData(1, arg0, SIZE_GRHWCONFIG);
    pt_wr(FEnum_grSstQueryBoards);
    ret = pt_rd();
    if (ret) 
        fifoOutData(0, arg0, SIZE_GRHWCONFIG);
    return ret;
}
uint32_t PT_CALL grSstQueryHardware(uint32_t arg0) {
    int ret = 0;
    fifoAddData(1, arg0, SIZE_GRHWCONFIG);
    pt_wr(FEnum_grSstQueryHardware);
    ret = pt_rd();
    if (ret)
        fifoOutData(0, arg0, SIZE_GRHWCONFIG);
    return ret;
}
void PT_CALL grSstResetPerfStats(void) {
    
    pt_wr(FEnum_grSstResetPerfStats);
}
uint32_t PT_CALL grSstScreenHeight(void) {
    
    pt_wr(FEnum_grSstScreenHeight);
    return pt_rd();
}
uint32_t PT_CALL grSstScreenWidth(void) {
    
    pt_wr(FEnum_grSstScreenWidth);
    return pt_rd();
}
void PT_CALL grSstSelect(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grSstSelect);
}
uint32_t PT_CALL grSstStatus(void) {
    
    pt_wr(FEnum_grSstStatus);
    return pt_rd();
}
uint32_t PT_CALL grSstVRetraceOn(void) {
    
    pt_wr(FEnum_grSstVRetraceOn);
    return pt_rd();
}
void PT_CALL grSstVidMode(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    pt_wr(FEnum_grSstVidMode);
}
uint32_t PT_CALL grSstVideoLine(void) {
    
    pt_wr(FEnum_grSstVideoLine);
    return pt_rd();
}
uint32_t PT_CALL grTexCalcMemRequired(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; 
    pt_wr(FEnum_grTexCalcMemRequired);
    return pt_rd();
}
void PT_CALL grTexClampMode(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    FIFO_GRFUNC(FEnum_grTexClampMode, 3);
}
void PT_CALL grTexCombine(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5, uint32_t arg6) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; pt[6] = arg5; pt[7] = arg6; 
    FIFO_GRFUNC(FEnum_grTexCombine, 7);
}
void PT_CALL grTexCombineFunction(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_grTexCombineFunction, 2);
}
void PT_CALL grTexDetailControl(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; 
    FIFO_GRFUNC(FEnum_grTexDetailControl, 4);
}
void PT_CALL grTexDownloadMipMap(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    wrTexInfo info;
    uint32_t addr = (uint32_t)((wrTexInfo *)arg3)->data, dlen;

    info.small = ((wrTexInfo *)arg3)->small;
    info.large = ((wrTexInfo *)arg3)->large;
    info.aspect = ((wrTexInfo *)arg3)->aspect;
    info.format = ((wrTexInfo *)arg3)->format;
    dlen =  grTexTextureMemRequired(GR_MIPMAPLEVELMASK_BOTH, (uint32_t)&info);

    fifoAddData(0, arg3, SIZE_GRTEXINFO);
    fifoAddData(0, addr, dlen);

    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = dlen;
    FIFO_GRFUNC(FEnum_grTexDownloadMipMap, 5);
}
void PT_CALL grTexDownloadMipMapLevel(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5, uint32_t arg6, uint32_t arg7) {
    wrTexInfo info;
    uint32_t dlen;

    info.small = arg2;
    info.large = arg2;
    info.aspect = arg4;
    info.format = arg5;
    dlen =  grTexTextureMemRequired(arg6, (uint32_t)&info);

    fifoAddData(0, arg7, dlen);

    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; pt[6] = arg5; pt[7] = arg6; pt[8] = arg7; pt[9] = dlen;
    FIFO_GRFUNC(FEnum_grTexDownloadMipMapLevel, 9);
}
void PT_CALL grTexDownloadMipMapLevelPartial(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5, uint32_t arg6, uint32_t arg7, uint32_t arg8, uint32_t arg9) {
    int texBytes, thisLOD, aspect;
    
    thisLOD = arg2;
    aspect = arg4;
    texBytes = 256 >> thisLOD;
    if (aspect & 0x04)
        texBytes >>= ((aspect & 0x03) + 1);
    texBytes >>= (arg5 < 0x08)? 2:1;
    if (texBytes <= 0)
        texBytes = 1;
    texBytes = texBytes * (arg9 - arg8 + 1) * 4;

    fifoAddData(0, arg7, texBytes);

    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; pt[6] = arg5; pt[7] = arg6; pt[8] = arg7; pt[9] = arg8; pt[10] = arg9; pt[11] = texBytes; 
    FIFO_GRFUNC(FEnum_grTexDownloadMipMapLevelPartial, 11);
}
void PT_CALL grTexDownloadTable(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    fifoAddData(0, arg2, (arg1 == 0x02)? SIZE_GUTEXPALETTE:SIZE_GUNCCTABLE);
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    FIFO_GRFUNC(FEnum_grTexDownloadTable, 3);
}
void PT_CALL grTexDownloadTablePartial(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4) {
    fifoAddData(0, arg2, (arg1 == 0x02)? (arg4 + 1)*sizeof(uint32_t):SIZE_GUNCCTABLE);
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; 
    FIFO_GRFUNC(FEnum_grTexDownloadTablePartial, 5);
}
void PT_CALL grTexFilterMode(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    FIFO_GRFUNC(FEnum_grTexFilterMode, 3);
}
void PT_CALL grTexLodBiasValue(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_grTexLodBiasValue, 2);
}
uint32_t PT_CALL grTexMaxAddress(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grTexMaxAddress);
    return pt_rd();
}
uint32_t PT_CALL grTexMinAddress(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grTexMinAddress);
    return pt_rd();
}
void PT_CALL grTexMipMapMode(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    FIFO_GRFUNC(FEnum_grTexMipMapMode, 3);
}
void PT_CALL grTexMultibase(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    pt_wr(FEnum_grTexMultibase);
}
void PT_CALL grTexMultibaseAddress(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; 
    pt_wr(FEnum_grTexMultibaseAddress);
}
void PT_CALL grTexNCCTable(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_grTexNCCTable, 2);
}
void PT_CALL grTexSource(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3) {
    fifoAddData(0, arg3, SIZE_GRTEXINFO);
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; 
    FIFO_GRFUNC(FEnum_grTexSource, 4);
}
uint32_t PT_CALL grTexTextureMemRequired(uint32_t arg0, uint32_t arg1) {
    fifoAddData(0, arg1, SIZE_GRTEXINFO);
    pt[1] = arg0; pt[2] = arg1; 
    pt_wr(FEnum_grTexTextureMemRequired);
    return pt_rd();
}
void PT_CALL grTriStats(uint32_t arg0, uint32_t arg1) {
    fifoAddData(1, arg0, sizeof(uint32_t));
    fifoAddData(2, arg1, sizeof(uint32_t));
    pt_wr(FEnum_grTriStats);
    fifoOutData(0, arg0, sizeof(uint32_t));
    fifoOutData(ALIGNED(sizeof(uint32_t)), arg1, sizeof(uint32_t));
}
uint32_t PT_CALL gu3dfGetInfo(uint32_t arg0, uint32_t arg1) {
    int ret;
#if PUSH_F3DF    
    int fd;
    uint32_t len;

    fd = open((char *)arg0, O_BINARY | O_RDONLY);
    if (fd == -1)
	return 0;
    len = lseek(fd, 0, SEEK_END);
    lseek(fd, 0, SEEK_SET);
    if (len > (MAX_3DF - ALIGNED(1)))
        len = (MAX_3DF - ALIGNED(1));
    read(fd, &m3df[ALIGNED(1) >> 2], len);
    close(fd);
    m3df[0] = len;
    pt_reg_wr(0xFB0, MAX_3DF);
#endif
    fifoAddData(0, (uint32_t)(basename((const char *)arg0)), sizeof(char[64]));
    pt[1] = arg0; pt[2] = arg1;
    pt_wr(FEnum_gu3dfGetInfo);
    ret = pt_rd();
    if (ret)
        fifoOutData(0, arg1, SIZE_GU3DFINFO);
    return ret;
}
uint32_t PT_CALL gu3dfLoad(uint32_t arg0, uint32_t arg1) {
    int ret;
    wr3dfInfo *info = (wr3dfInfo *)arg1;
    fifoAddData(0, (uint32_t)(basename((const char *)arg0)), sizeof(char[64]));
    pt[1] = arg0; pt[2] = arg1; 
    pt_wr(FEnum_gu3dfLoad);
    ret = pt_rd();
    if (ret) {
        memcpy(info->data, &m3df[ALIGNED(1) >> 2], info->mem_required);
        if (texTableValid(((wr3dfHeader *)info->header)->format))
            fifoOutData(SIZE_GU3DFHEADER, (uint32_t)(info->table), SIZE_GUTEXTABLE);
    }
    return ret;
}
void PT_CALL guAADrawTriangleWithClip(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    fifoAddData(1, arg0, SIZE_GRVERTEX);
    fifoAddData(2, arg1, SIZE_GRVERTEX);
    fifoAddData(3, arg2, SIZE_GRVERTEX);
    FIFO_GRFUNC(FEnum_guAADrawTriangleWithClip, 3);
}
void PT_CALL guAlphaSource(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_guAlphaSource, 1);
}
void PT_CALL guColorCombineFunction(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_guColorCombineFunction, 1);
}
void PT_CALL guDrawPolygonVertexListWithClip(uint32_t arg0, uint32_t arg1) {
    fifoAddData(0, arg1, arg0 * SIZE_GRVERTEX);
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_guDrawPolygonVertexListWithClip, 2);
}
void PT_CALL guDrawTriangleWithClip(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    fifoAddData(1, arg0, SIZE_GRVERTEX);
    fifoAddData(2, arg1, SIZE_GRVERTEX);
    fifoAddData(3, arg2, SIZE_GRVERTEX);
    FIFO_GRFUNC(FEnum_guDrawTriangleWithClip, 3);
}
void PT_CALL guEndianSwapBytes(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_guEndianSwapBytes);
}
void PT_CALL guEndianSwapWords(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_guEndianSwapWords);
}
void PT_CALL guFogGenerateExp2(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    pt_wr(FEnum_guFogGenerateExp2);
    fifoOutData(0, arg0, sizeof(uint8_t[64]));
}
void PT_CALL guFogGenerateExp(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    pt_wr(FEnum_guFogGenerateExp);
    fifoOutData(0, arg0, sizeof(uint8_t[64]));
}
void PT_CALL guFogGenerateLinear(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    pt_wr(FEnum_guFogGenerateLinear);
    fifoOutData(0, arg0, sizeof(uint8_t[64]));
}
float PT_CALL guFogTableIndexToW(uint32_t arg0) {
    float ret;
    uint32_t r;
    pt[1] = arg0; 
    pt_wr(FEnum_guFogTableIndexToW);
    r = pt_rd();
    memcpy(&ret, &r, sizeof(uint32_t));
    return ret;
}
void PT_CALL guMPDrawTriangle(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; 
    pt_wr(FEnum_guMPDrawTriangle);
}
void PT_CALL guMPInit(void) {
    
    pt_wr(FEnum_guMPInit);
}
void PT_CALL guMPTexCombineFunction(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_guMPTexCombineFunction);
}
void PT_CALL guMPTexSource(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    pt_wr(FEnum_guMPTexSource);
}
void PT_CALL guMovieSetName(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_guMovieSetName);
}
void PT_CALL guMovieStart(void) {
    
    pt_wr(FEnum_guMovieStart);
}
void PT_CALL guMovieStop(void) {
    
    pt_wr(FEnum_guMovieStop);
}
uint32_t PT_CALL guTexAllocateMemory(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5, uint32_t arg6, uint32_t arg7, uint32_t arg8, uint32_t arg9, uint32_t arg10, uint32_t arg11, uint32_t arg12, uint32_t arg13, uint32_t arg14) {
    uint32_t mmid;
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; pt[6] = arg5; pt[7] = arg6; pt[8] = arg7; pt[9] = arg8; pt[10] = arg9; pt[11] = arg10; pt[12] = arg11; pt[13] = arg12; pt[14] = arg13; pt[15] = arg14; 
    pt_wr(FEnum_guTexAllocateMemory);
    mmid = pt_rd();
    if (mmid != -1)
        guTexRecord(mmid, arg1, arg6, arg7, arg8, arg4);
    return mmid;
}
uint32_t PT_CALL guTexChangeAttributes(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5, uint32_t arg6, uint32_t arg7, uint32_t arg8, uint32_t arg9, uint32_t arg10, uint32_t arg11) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; pt[6] = arg5; pt[7] = arg6; pt[8] = arg7; pt[9] = arg8; pt[10] = arg9; pt[11] = arg10; pt[12] = arg11; 
    pt_wr(FEnum_guTexChangeAttributes);
    return pt_rd();
}
void PT_CALL guTexCombineFunction(uint32_t arg0, uint32_t arg1) {
    pt[1] = arg0; pt[2] = arg1; 
    FIFO_GRFUNC(FEnum_guTexCombineFunction, 2);
}
void PT_CALL guTexCreateColorMipMap(void) {
    
    pt_wr(FEnum_guTexCreateColorMipMap);
}
void PT_CALL guTexDownloadMipMap(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    uint32_t texBytes  = guTexSize(arg0, 0x0F);
    if (texBytes)
        fifoAddData(0, arg1, texBytes);
    if (arg2)
        fifoAddData(0, arg2, SIZE_GUNCCTABLE);
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = texBytes;
    FIFO_GRFUNC(FEnum_guTexDownloadMipMap, 4);
}
void PT_CALL guTexDownloadMipMapLevel(uint32_t arg0, uint32_t arg1, uint32_t arg2) {
    void **src = (void **)arg2;
    uint8_t pad[ALIGNED(1)] = { 0 };
    uint32_t texBytes  = guTexSize(arg0, arg1);
    if (texBytes) {
        fifoAddData(0, (uint32_t)(*src), texBytes);
        fifoAddData(0, (uint32_t)pad, ALIGNED(1));
        *src = (void *)(((uint32_t)*src) + texBytes);
    }
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = texBytes;
    FIFO_GRFUNC(FEnum_guTexDownloadMipMapLevel, 4);
}
uint32_t PT_CALL guTexGetCurrentMipMap(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_guTexGetCurrentMipMap);
    return pt_rd();
}
uint32_t PT_CALL guTexGetMipMapInfo(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_guTexGetMipMapInfo);
    return pt_rd();
}
uint32_t PT_CALL guTexMemQueryAvail(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_guTexMemQueryAvail);
    return pt_rd();
}
void PT_CALL guTexMemReset(void) {
    
    pt_wr(FEnum_guTexMemReset);
    guTexReset();
}
void PT_CALL guTexSource(uint32_t arg0) {
    pt[1] = arg0; 
    FIFO_GRFUNC(FEnum_guTexSource, 1);
}
void PT_CALL grLfbBegin(void) {
    
    pt_wr(FEnum_grLfbBegin);
}
void PT_CALL grLfbBypassMode(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grLfbBypassMode);
}
void PT_CALL grLfbEnd(void) {
    
    pt_wr(FEnum_grLfbEnd);
}
uint32_t PT_CALL grLfbGetReadPtr(uint32_t arg0) {
    uint32_t ret;
    pt[1] = arg0; 
    pt_wr(FEnum_grLfbGetReadPtr);
    ret = pt_rd();
    if (ret == 0)
        ret = (uint32_t)vgLfb;
    return ret;
}
uint32_t PT_CALL grLfbGetWritePtr(uint32_t arg0) {
    uint32_t ret;
    pt[1] = arg0; 
    pt_wr(FEnum_grLfbGetWritePtr);
    ret = pt_rd();
    if (ret == 0)
        ret = (uint32_t)vgLfb;
    return ret;
}
void PT_CALL grLfbOrigin(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grLfbOrigin);
}
void PT_CALL grLfbWriteMode(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grLfbWriteMode);
}
uint32_t PT_CALL grSstOpen(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5) {
    uint32_t ret, wait = 1;
    if (!grGlidePresent)
        grGlideInit();
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; pt[6] = arg5;
    pt[7] = (uint32_t)lfb;
    pt_wr(FEnum_grSstOpen);
    ret = pt_rd();
    while (ret && wait)
        wait = pt_reg_rd(0xFB8);
    if (ret) grGammaCorrectionValue(0x3FD9999AU);   /* OSA §glide-gamma — SST1 grSstOpen: 1.7 (sst1 gsst.c) */
    return ret;
}
void PT_CALL grSstPassthruMode(uint32_t arg0) {
    pt[1] = arg0; 
    pt_wr(FEnum_grSstPassthruMode);
}
void PT_CALL guFbReadRegion(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5) {
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; pt[6] = arg5; 
    pt_wr(FEnum_guFbReadRegion);
    memcpy((uint8_t *)arg4, &mdata[ALIGNED(1) >> 2], (arg3 * arg5));
}
void PT_CALL guFbWriteRegion(uint32_t arg0, uint32_t arg1, uint32_t arg2, uint32_t arg3, uint32_t arg4, uint32_t arg5) {
    fifoAddData(0, arg4, (arg3 * arg5));
    pt[1] = arg0; pt[2] = arg1; pt[3] = arg2; pt[4] = arg3; pt[5] = arg4; pt[6] = arg5; 
    pt_wr(FEnum_guFbWriteRegion);
}
void PT_CALL grSplash(void) {
    
    pt_wr(FEnum_grSplash0);
}
/* End - generated by wrapper_genfuncs */

BOOL APIENTRY DllMain( HINSTANCE hModule,
        DWORD dwReason,
        LPVOID lpReserved
        )
{
    static char cbref, *refcnt;
    uint32_t HostRet;
    OSVERSIONINFO osInfo;
    DRVFUNC drv;
    osInfo.dwOSVersionInfoSize = sizeof(OSVERSIONINFO);
    GetVersionEx(&osInfo);
    HookPatchfxCompat(&osInfo);
    osaDrvInit(&drv);

    switch(dwReason) {
        case DLL_THREAD_ATTACH:
            break;
        case DLL_THREAD_DETACH:
            break;
        case DLL_PROCESS_ATTACH:
            if (drv.Init()) {
                if (InitGlidePTMMBase(&drv)) {
                    drv.Fini();
                    refcnt = (ptm)? (char *)&mdata[1]:&cbref;
                    (*refcnt)++;
                    return (ptm)? TRUE:FALSE;
                }
                drv.Fini();
                mdata[1] = 1;
                refcnt = (char *)&mdata[1];
            }
            else {
                osaLog("cannot open %s (error %lu)", osaIsNT() ? "\\\\.\\OSAPT (osapt.sys)" : "OSAPT.VXD", GetLastError());   /* OSA */
                refcnt = &cbref;
                (*refcnt)++;
                return FALSE;
            }
#ifdef DEBUG_FXSTUB
	    logfp = fopen(LOG_FNAME, "w");
#endif
	    DPRINTF("ptm 0x%08x, lfb 0x%08x\n", (uint32_t)ptm, (uint32_t)lfb);
            memcpy(&vgLfb[(SHLFB_SIZE - ALIGNBO(1)) >> 2], buildstr, ALIGNED(1));
	    HostRet = pt_reg_wr(0xFBC, (0xA0UL << 12) | GLIDEVER);   /* OSA */
	    if (HostRet != ((GLIDEVER << 8) | 0xA0UL)) {
		DPRINTF("Error - Glide init failed 0x%08x\n", HostRet);
		return FALSE;
	    }
            DisableThreadLibraryCalls(hModule);
            break;
        case DLL_PROCESS_DETACH:
            if (--(*refcnt))
                break;
            if (!osaHdr)                       /* OSA — never mapped (attach failed) */
                break;
	    if (grGlidePresent)
		grGlideShutdown();
	    pt_reg_wr(0xFBC, (0xD0UL << 12) | GLIDEVER);   /* OSA */
            memset(&vgLfb[(SHLFB_SIZE - ALIGNBO(1)) >> 2], 0, ALIGNED(1));
            mfifo[1] = 0;
            if (drv.Init()) {
                FiniGlidePTMMBase(&drv);
                drv.Fini();
            }
#ifdef DEBUG_FXSTUB
	    fclose(logfp);
#endif
            break;
    }

    return TRUE;
}
