#!/usr/bin/env python3
"""tools/dslc-test.py — dslc 검사기의 «음성 표본» 스위트.

★검사기가 실물이면 그 증거는 「통과한다」가 아니라 **「무엇을 거부하는가」**다.
아래 각 표본은 정확히 한 규칙을 어기고, 그 규칙의 메시지가 나와야 통과다.

  tools/dslc-test.py            # 전부
  tools/dslc-test.py -v         # 각 표본의 실제 에러도 찍는다
"""
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from dslc.lexer import DslError            # noqa: E402
from dslc.driver import compile_text       # noqa: E402
from dslc.embackend import EmBackend       # noqa: E402

# ── 표본의 서두 — **정본을 include 한다** ──────────────────────────────────
#
# ★`.dsl` 이 쓰는 그 헤더를 그대로 쓴다 — 표본이 어휘의 사본을 다시 만들면 표면이
#   바뀐 뒤 표본이 **자기가 겨눈 규칙에 닿기도 전에** 죽는다.
PRE = 'include "prelude.dsl";\n'
FAM = PRE + 'family alu_fn(d, s) { add { d = d + s; } }\n'


DSLDIR = os.path.normpath(os.path.join(
    HERE, "..", "src", "guest", "cpu", "x86", "jit", "dsl"))
# ★합성 표본의 «자리» — `include` 가 여기서 풀린다.
SYN = os.path.join(DSLDIR, "<t>.dsl")


def run(text, src=SYN):
    """(에러 목록, 치명적 파싱 에러) — 검사기가 낸 것 전부.

    ★`src` 는 «어디서 읽었나» 다 — `include` 가 그 경로를 기준으로 푼다.  합성
      표본도 이제 `include "prelude.dsl";` 을 쓰므로 기본값이 **dsl 디렉터리 안**
      이어야 한다 (`SYN`).  실물 소스를 돌릴 때는 진짜 경로를 준다 — 안 주면
      양성 표본이 「그 파일이 없다」로 죽고, 그건 게이트가 «없어지는» 방식이다
      (실측: 2026-09-07 에 15/44)."""
    try:
        prog, ck, _ = compile_text(text, src)
    except DslError as e:
        return [], str(e)
    return ck.errors, None


CASES = []


def case(name, rule, needle, text, expect_count=None):
    CASES.append(dict(name=name, rule=rule, needle=needle, text=text,
                      expect_count=expect_count))


OP = """
proc t_p<w: width, f: alu_fn, dk: opnd_kind{REG|MEM}, sk: opnd_kind>(o0: opnd<dk, w>, o1: opnd<sk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    place src = operand<sk, w>(o1);
    f(dst, src);
%s
}
"""

# ── ① 모든 경로가 done 이나 폴트로 끝나야 한다 (이탈은 셋뿐 — 흘러내림 금지) ──
case("done-missing", "①", "★①:", FAM + (OP % ""))
case("done-missing-one-arm", "①", "★①:", FAM + """
proc t_p<w: width, f: alu_fn, dk: opnd_kind{REG|MEM}, sk: opnd_kind>(o0: opnd<dk, w>, o1: opnd<sk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    place src = operand<sk, w>(o1);
    let a = dst;
    if a == 0 { done; }
    f(dst, src);
}
""")

# ── ② commit 뒤로 폴트 가능 연산이 없어야 한다 (폴트는 commit 앞에서만) ─────
# ★MEM 이 «닿는» 특수화에서만 걸린다 (⑤ 의 정밀도).  폭당 5, 전체 15.
case("commit-then-fault", "②+⑤", "★②:", FAM + """
proc t_p<w: width, dk: opnd_kind{REG|MEM}, sk: opnd_kind>(o0: opnd<dk, w>, o1: opnd<sk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    place src = operand<sk, w>(o1);
    commit {
        dst = src;
    }
    done;
}
""", expect_count=15)

# ── ④ 산술 플래그 전수 (각 비트 = 유도 · 보존 · `undef`) ───────────────────
case("flag-not-exhaustive", "④", "전수 검사",
     PRE + "family g(d, s) { and { d = d & s; } }" + (OP % "    done;").replace("alu_fn", "g"))
case("undef-overrides-derived", "④", "조용히 그만 비교한다",
     PRE + "family g(d, s) { add { d = d + s; FLAG.CF = undef(0); } }"
     + (OP % "    done;").replace("alu_fn", "g"))
case("undef-on-flagless", "④", "플래그를 내지 않는데",
     PRE + "family g(d, s) { mv { d = s; FLAG.CF = undef(0); } }"
     + (OP % "    done;").replace("alu_fn", "g"))
case("value-compound", "④", "프리미티브 «한 번»",
     PRE + "family g(d, s) { weird { d = (d + s) + s; } }"
     + (OP % "    done;").replace("alu_fn", "g"))
case("two-prims", "④", "프리미티브를 둘 이상",
     PRE + "family g(d, s) { two { d = d + s; flags(d & s); } }"
     + (OP % "    done;").replace("alu_fn", "g"))

# ── ⑥ 죽은 자원 읽기 (자원 읽기는 관측 가능하다 — MMIO · A/D 비트 · #AC) ─────
# ★「MOV 가 목적지를 읽는」 꼴은 **표현 불가능**이다 — family 멤버가 자리를
#   받으므로 읽기가 본문에서 유도된다.  규칙은 「읽어 놓고 안 쓰는」 다른 경우를
#   막는다.
case("dead-resource-read", "⑥", "★⑥:", FAM + """
proc t_p<w: width, f: alu_fn, dk: opnd_kind{REG|MEM}, sk: opnd_kind>(o0: opnd<dk, w>, o1: opnd<sk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    place src = operand<sk, w>(o1);
    let x = dst;
    f(dst, src);
    done;
}
""", expect_count=18)

# ── 자리 규칙: 구멍에는 쓸 수 없다 (구멍은 읽기 전용 자리다) ─────────────────
case("write-to-hole", "자리", "쓸 수 없는 자리", FAM + """
proc t_p<w: width, k: opnd_kind{IMM}>(o0: opnd<k, w>) -> u64 opcall {
    place p = operand<k, w>(o0);
    p = 1;
    done;
}
""", expect_count=3)

# ── 의존 축: 다른 경우의 페이로드는 «이름이 없다» ───────────────────────────
case("dependent-axis-field", "의존 축", "이름이 없다", PRE + """
fn bad<k: opnd_kind, w: width>(i: opnd_index) -> place<w> {
    return GPR<w>[k.slot];
}
proc t_p<w: width, k: opnd_kind>(o0: opnd<k, w>) -> u64 opcall {
    place p = bad<k, w>(0);
    let x = p;
    done;
}
""")

# ── 도달 불가 문 ──────────────────────────────────────────────────────────
case("unreachable", "①", "도달할 수 없는", FAM + """
proc t_p<w: width, dk: opnd_kind{REG|MEM}>(o0: opnd<dk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    done;
    dst = 1;
}
""")

# ── 렉시컬 규칙 (뜻이 다르면 표기도 다르다 — C 표기를 물려받지 않는다) ─────────
case("return-in-op", "이탈 어휘", "`return` 은 `fn` 안에서만", FAM + """
proc t_p<w: width, dk: opnd_kind{REG}>(o0: opnd<dk, w>) -> u64 opcall { return 1; }
""")
case("no-andand", "렉시컬", "`&&`", FAM + """
proc t_p<w: width>() -> u64 opcall { if 1 && 1 { done; } done; }
""")
case("no-oror", "렉시컬", "`||`", FAM + """
proc t_p<w: width>() -> u64 opcall { if 1 || 1 { done; } done; }
""")
case("deferred-probe", "미구현 어휘", "아직 구현되지 않은 어휘", FAM + """
proc t_p<w: width, dk: opnd_kind{REG|MEM}>(o0: opnd<dk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    let x = probe dst;
    done;
}
""")
case("deferred-loop", "미구현 어휘", "아직 구현되지 않은 어휘", FAM + """
proc t_p<w: width>() -> u64 opcall { loop { done; } }
""")

# ── family 인수 계약 ──────────────────────────────────────────────────────
case("arity", "family", "인수", FAM + """
proc t_p<w: width, f: alu_fn, dk: opnd_kind{REG|MEM}>(o0: opnd<dk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    f(dst);
    done;
}
""")
case("free-name", "family", "family 인수가 아닌",
     PRE + "family g(d, s) { bad { d = d + zz; } }"
     + (OP % "    done;").replace("alu_fn", "g"))


# ── 타입 — 「거절할 것을 거절한다」 ──────────────────────────────────────
#
# ★이 묶음이 타입 검사의 «이빨» 이다.  표면을 읽는 것만으로는 검사기가 아니다 —
#   무엇을 거부하는지가 그 증거다.

case("param-width-missing", "구멍 폭", "폭 인수가 필요하다", PRE + """
type h<w: width> = { imm: imm_val }
fn f<w: width>(o: h<w>) -> place<w> { return HOLE<w>[o.imm]; }
""")
case("index-type-mem", "첨자 타입", "첨자는 `offset`", PRE + """
type h<w: width> = { seg: seg_num, reg: reg_slot }
fn f<w: width>(o: h<w>) -> place<w> { return MEM<w>[o.seg : o.reg]; }
""")
case("index-type-gpr", "첨자 타입", "첨자는 `reg_slot`", PRE + """
type h<w: width> = { ea: offset }
fn f<w: width>(o: h<w>) -> place<w> { return GPR<w>[o.ea]; }
""")
case("arith-on-reg-slot", "offset 산술", "산술 피연산자가 아니다", PRE + """
type h<w: width> = { reg: reg_slot, disp: disp_val }
fn f<w: width>(o: h<w>) -> offset { return o.reg + o.disp; }
""")
case("let-reassign", "렉시컬", "불변이다", FAM + """
proc t_p<w: width, f: alu_fn, dk: opnd_kind{REG|MEM}, sk: opnd_kind>(o0: opnd<dk, w>, o1: opnd<sk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    place src = operand<sk, w>(o1);
    let z = 0;
    z = 1;
    f(dst, src);
    done;
}
""")
case("is-case-typo", "축", "경우 `REGG` 가 없다", PRE + """
type h<w: width> = { reg: reg_slot }
fn f<k: opnd_kind, w: width>(o: h<w>) -> place<w> {
    if k is REGG { return GPR<w>[o.reg]; }
    return GPR<w>[o.reg];
}
""")
case("fn-ret-type", "반환 타입", "`place` 를 반환한다고 선언됐는데", PRE + """
type h<w: width> = { disp: disp_val }
fn f<w: width>(o: h<w>) -> place<w> { return o.disp; }
""")

# ── ⑯ 포트 자원의 «타입 이빨» (IN/OUT 어휘) ──────────────────────────────
#
# ★`PORT` 는 여섯째 자원이고, 앞 다섯과 갈리는 성질이 하나다: **읽기가 순수하지
#   않다**.  그 사실이 계약에 `volatile` 로 실리고 RMW 병합을 막는다.
# ★여기 있는 셋은 「값이 어디에 꽂힐 수 있나」를 **타입**이 지키는지 본다.

# ★★겨누는 규칙은 「자리의 색인은 그 자리가 요구하는 **타입**이어야 한다」이다.
case("regslot-into-mem", "⑯", "`offset` 여야 하는데", PRE + """
type h<w: width> = { seg: seg_num, rs: reg_slot }
fn bad<w: width>(o: h<w>) -> place<w> { return MEM<w>[o.seg : o.rs]; }
family f_(d) { m { d = d; } }
proc o__p<w: width, f: f_>(o0: h<w>) -> u64 opcall { place a = bad<w>(o0); f(a); done; }
""")

case("segnum-into-gpr", "⑯", "`reg_slot` 여야 하는데", PRE + """
type h<w: width> = { sn: seg_num }
fn bad<w: width>(o: h<w>) -> place<w> { return GPR<w>[o.sn]; }
family f_(d) { m { d = d; } }
proc o__p<w: width, f: f_>(o0: h<w>) -> u64 opcall { place a = bad<w>(o0); f(a); done; }
""")

# ── ⑭ 폭 축의 «부분집합» (IMUL) ──────────────────────────────────────────
#
# ★x86 의 IMUL 2/3-피연산자에는 바이트 폼이 «없다».  그걸 방어 코드가 아니라 축의
#   부재로 말하려고 `width{2|4}` 를 쓴다.  그러면 축이 **거절할 것을
#   거절해야** 한다 — 폭이 아닌 값은 오타이고, 조용히 무시되면 그 특수화가
#   «안 만들어진 채» 지나간다.
case("width-subset-bogus", "축 부분집합", "폭 축에", FAM + """
proc t_p<w: width{2|3}, f: alu_fn, dk: opnd_kind{REG}, sk: opnd_kind{REG}>(o0: opnd<dk, w>, o1: opnd<sk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    place src = operand<sk, w>(o1);
    f(dst, src);
    done;
}
""")

# ── ⑮ 값 파라미터의 «타입» ────────────────────────────────────────────────
#
# ★값 파라미터는 번역 타임 인수라 축이 아니지만, 그 타입은 실제로 일을 한다 — `gpr_num` 은
#   `GPR<w>[…]` 에 꽂히고 `opnd_index` 는 못 꽂힌다.  안 세면 오타가 조용히
#   «불투명한 정수» 로 먹히고, 그 fn 이 만드는 자리가 통째로 엉뚱해진다.
case("vparam-type-unknown", "값 파라미터 타입", "알 수 없는 값 파라미터 타입", """
fn fixed<w: width>(r: gpr_slotnum) -> place<w> {
    return GPR<w>[r];
}
""")

# ★`opnd_index` 는 «어느 자리인가» 이지 «어느 레지스터인가» 가 아니다.  GPR 의
#   첨자로 쓰면 타입이 거절한다 — IMPORT_TYPES 의 이빨과 같은 것.
case("opnd-index-not-a-reg", "첨자 타입", "첨자는 `reg_slot`", PRE + """
fn bad<w: width>(i: opnd_index) -> place<w> {
    return GPR<w>[i];
}
""")

# ── ⑯ 다중 결과 — 되쓰기 자리 수가 «결과 수» 와 같아야 한다 ────────────────
#
# ★`lo, hi = …` 는 「한 번 계산해 자리 둘에 쓴다」이다.  결과가 하나인 연산자에
#   자리를 둘 붙이면 그건 셋째 값이 «어디서 오는지» 를 아무도 모른다는 뜻이다.
case("multi-result-arity", "다중 결과", "되쓰기 자리가", PRE + """
family bad_fn(lo, hi, a, s) {
    add { lo, hi = a + s; }
}
proc t_p<w: width, f: bad_fn, dk: opnd_kind{REG}, sk: opnd_kind{REG}>(o0: opnd<dk, w>, o1: opnd<sk, w>) -> u64 opcall {
    place dst = operand<dk, w>(o0);
    place src = operand<sk, w>(o1);
    f(dst, src, dst, src);
    done;
}
""")


def main(argv):
    verbose = "-v" in argv
    bad = 0
    for c in CASES:
        errs, fatal = run(c["text"])
        got = "\n".join(errs) if errs else (fatal or "")
        ok = c["needle"] in got
        if ok and c["expect_count"] is not None:
            ok = len(errs) == c["expect_count"]
        if not ok:
            bad += 1
        print("%-24s %-8s %s" % (c["name"], c["rule"], "OK" if ok else "**FAIL**"))
        if verbose or not ok:
            if c["expect_count"] is not None:
                print("      에러 수 = %d (기대 %d)" % (len(errs), c["expect_count"]))
            for line in (errs[:2] if errs else [fatal or "(에러 없음)"]):
                print("      %s" % line)

    # ── ⑯ `volatile` 이 **RMW 병합을 막는가** (포트 읽기는 순수하지 않다) ──────────────────────
    #
    # ★타입 표본 셋은 「어디에 꽂히나」만 본다.  어휘가 «산» 동작은 이것이다:
    #   `MEM` 은 읽기+쓰기가 하나(rw)로 병합되고 `PORT` 는 **안 된다**.  접근
    #   자체가 부수효과인 자원에서 병합은 «장치 접근을 하나 없애는 것» 이다.
    # ★`volatile` 을 단 자리가 지금 없어 이 표본은 없다 — 속성 자체(파서·계약·백엔드)는
    #   살아 있으니, `volatile` 을 다는 자리가 다시 생기면 표본도 같이 세운다.
    # ── 양성: 실물 소스가 «전부» 검사를 통과한다 ──────────────────────
    npos, cbc = 0, {}
    DSLD = os.path.normpath(os.path.join(HERE, "..", "src", "guest", "cpu", "x86", "jit", "dsl"))
    for name in sorted(n for n in os.listdir(DSLD) if n.endswith(".dsl")):
        src = os.path.normpath(os.path.join(
            HERE, "..", "src", "guest", "cpu", "x86", "jit", "dsl", name))
        text = open(src, encoding="utf-8").read()
        errs, fatal = run(text, src)
        ok = not errs and not fatal
        npos += 1
        detail = ""
        if ok:
            prog, ck, contracts = compile_text(text, src)
            nspec = sum(len(v) for v in contracts.values())
            nfspec = sum(len(v) for v in ck.fn_contracts.values())
            opc = [c for per in contracts.values() for _, c in per]
            fnc = [c for per in ck.fn_contracts.values() for _, c in per]
            nimp = max([len(c.imports) for c in opc + fnc] + [0])
            # ★«자리» 는 특수화를 가로질러 센다 — 한 특수화가 보는 것과 다르다.
            site = lambda cs: len({(i["name"], i["inst"]) for c in cs for i in c.imports})
            detail = ("자리 proc 특수화 %d (import 자리 %d) · fn 특수화 %d (자리 %d) · "
                      "한 특수화 최대 %d"
                      % (nspec, site(opc), nfspec, site(fnc), nimp))
            if prog.place_procs:
                # ★백엔드도 «어디서 읽었나» 를 안다 — 시그니처 어휘(`types.dsl`)를
                #   그 디렉터리에서 찾는다.  `<src>` 를 주면 리포 루트를 뒤진다.
                cbc[name] = EmBackend(prog, ck, contracts).emit(src)
        else:
            bad += 1
            detail = fatal or errs[0]
        print("%-24s %-8s %s" % (name + " (양성)", "—", "OK" if ok else "**FAIL**"))
        print("      %s" % detail)

    # ── ★식 «내리기» 의 실행 오라클도 여기서 돈다 ─────────────────────────
    #   ★따로 두면 아무도 안 돌리고, 안 돌리는 검증기는 썩는다 —
    #     인코더 단위 시험이 그렇게 썩어 지웠다 (2026-12-29).
    import subprocess
    r = subprocess.run([sys.executable, os.path.join(HERE, "dslc-calc-test.py"),
                        "-n", "600"], capture_output=True, text=True)
    line = (r.stdout.strip().splitlines() or ["(출력 없음)"])[-1]
    print("\n%-24s %-8s %s" % ("calc 내리기 오라클", "—",
                               "OK" if r.returncode == 0 else "**FAIL**"))
    print("      %s" % line)
    if r.returncode != 0:
        sys.stdout.write(r.stdout)
        bad += 1

    print("\n%d/%d 통과" % (len(CASES) + npos + 1 - bad, len(CASES) + npos + 1))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
