/* ── 번역 코드가 부르는 «손으로 쓴» 겹 — 숨은 상태·세그먼트 적재 ─────────────
 *
 * ★방출기(jit_fast · dslc proc)가 이 겹들을 §call-stub(`jit_stubs.inc`)이나 재배치 심볼(`jit_syms.inc`)로 부른다.
 * ★handlers.c 의 static 들(`seg_is_realmode_style`·`load_seg_*`)을 그대로 쓰므로
 *   handlers.c 가 include 한다.
 * ─────────────────────────────────────────────────────────────────────────── */

/* ── 숨은 상태 읽기/쓰기 (CPUID/SMSW/SLDT/STR) ────────────────────────────
 *
 * ★`inout`(`jit_helper_inout` → `ioport_dispatch`)과 **같은 부류**다: 규칙이 우리 층 «밖» 에 있다 — CPUID 는
 *   `cpuid_compute`, TSC/MSR 은 백엔드(`v->ops->read_msr`)와 `msr_emu`, MSW 는 CR0.
 *   ∴ 여기서 그 규칙을 **다시 적지 않는다**.  DSL 이 적는 것은 「무엇이 어느 방향으로」
 *   이고, 자원 배치(EAX/EBX/ECX/EDX · EDX:EAX)는 기존 C 가 그대로 진다.
 * ★그래서 이 함수들은 **정본을 부르는 얇은 겹**이다. */
JIT_ABI BOOLEAN jit_helper_cpuid(jit_cpu_t *c, UINT32 w)
{
    (void)w; UINT32 a, b, cc, d;
    /* Leaf 1 은 적재된 마이크로코드에서 IA32_BIOS_SIGN_ID 를 다시 래치한다 —
     * BIOS 가 이 명령 앞뒤로 0x8B 를 지우고 되읽는다. */
    if ((UINT32)c->gpr[0] == 1) msr_emu_ucode_latch();
    cpuid_compute((UINT32)c->gpr[0], (UINT32)c->gpr[1], &a, &b, &cc, &d);
    c->gpr[0] = (c->gpr[0] & ~0xFFFFFFFFull) | a;    /* eax */
    c->gpr[3] = (c->gpr[3] & ~0xFFFFFFFFull) | b;    /* ebx */
    c->gpr[1] = (c->gpr[1] & ~0xFFFFFFFFull) | cc;   /* ecx */
    c->gpr[2] = (c->gpr[2] & ~0xFFFFFFFFull) | d;    /* edx */
    return TRUE;
}

/* ── 세그먼트 «적재» — 한 벌 (segload) ─────────────────────────────────────
 *
 * ★쓰기가 «적재» 다: 선택자를 넣는 것이 아니라 기술자를 걷고 캐시를 채운다.
 *   리얼/PM 이 갈리고 PM 은 #GP/#NP 를 낼 수 있다.
 * ★반환이 3-상태다 — 번역 코드는 FAULT 면 bail 한다 (인터프리터가 다시 하고 그때 전달).
 *     0 = 적재됨 · 1 = 폴트(분류됨) · 2 = 이 경로가 못 낸다 */
JIT_ABI UINT32 jit_helper_segload(jit_cpu_t *c, int sg, UINT16 sel)
{
    if (seg_is_realmode_style(c)) { load_seg_realmode(c, sg, sel); return 0u; }
    { pmseg_res_t r_ = load_seg_protected_ex(c, sg, sel);
      if (r_ == PMSEG_FAULT) return 1u;
      if (r_ != PMSEG_OK)    return 2u; }
    return 0u;
}

