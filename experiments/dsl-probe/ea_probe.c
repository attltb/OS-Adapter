/* 일회성 프로브 — 「값에 달린 주소」의 `add` 가 EA 머리의 «어디» 에 나오나. */
#include <stdio.h>
#include <stddef.h>
#include <string.h>
#include "host/shim/efi.h"
#include "vm.h"
#include "guest/cpu/x86/jit/interp.h"
#include "guest/cpu/x86/jit/jit_internal.h"
#include "guest/cpu/x86/jit/jit_emit.h"
#include "guest/cpu/x86/jit/jit_regdisp.inc"
#include "guest/cpu/x86/jit/ea_head.inc"

static void hex(const char *tag, const UINT8 *b, UINT32 n)
{ printf("%-10s (%2u B) ", tag, n); for (UINT32 i=0;i<n;i++) printf("%02X ", b[i]); printf("\n"); }

static UINT32 bake(UINT8 add, UINT8 a32, UINT8 *out, UINT32 cap, UINT32 *off_len)
{
    jea_t J; memset(&J, 0, sizeof J);
    J.base = 3; J.base_w = a32?4:2; J.index = 0xFF; J.index_w = 0; J.shift = 0;
    J.seg = 3; J.a32 = a32; J.w = 4; J.disp = 0x10; J.add = add;
    jit_emit_t e = { out, 0, cap, 0, 0 , 0 };
    UINT32 sites[8]; int ns = 0;
    /* 오프셋 반쪽만 따로 재서 «경계» 를 안다 */
    if (off_len) { UINT8 tmp[256]; jit_emit_t e2 = { tmp, 0, sizeof tmp, 0, 0 , 0 };
                   if (jit_emit_ea_offset_live(&e2, &J, JR_RSI, JR_RDI, FALSE) != 0) return 0;
                   *off_len = e2.len; }
    if (jit_emit_fast_ea_head_live(&e, &J, JR_RSI, JR_RDI, FALSE, 0, sites, &ns, FALSE) != 0)
        return 0;
    return e.len;
}

int main(void)
{
    for (UINT8 a32 = 0; a32 <= 1; a32++) {
        UINT8 b0[512], b1[512]; UINT32 ol = 0;
        UINT32 n0 = bake(0,      a32, b0, sizeof b0, &ol);
        UINT32 n1 = bake(JR_R8,  a32, b1, sizeof b1, NULL);
        printf("=== a32=%u · 오프셋 반쪽 %u B ===\n", a32, ol);
        if (!n0 || !n1) { printf("  못 구웠다\n"); continue; }
        printf("  add 없음 %u B · add 있음 %u B · 늘어난 것 %d B\n", n0, n1, (int)n1-(int)n0);
        /* 경계 앞은 같아야 하고, 끼워진 것이 add(+mask) 여야 하고, 뒤도 같아야 한다 */
        int pre  = (ol <= n0 && ol <= n1) && !memcmp(b0, b1, ol);
        UINT32 ins = n1 - n0;
        int post = (n1 >= ol + ins) && !memcmp(b0 + ol, b1 + ol + ins, n0 - ol);
        printf("  ★경계 «앞» 동일: %s · «뒤» 동일: %s\n", pre?"예":"아니오", post?"예":"아니오");
        hex("끼워진 것", b1 + ol, ins);
    }
    return 0;
}
