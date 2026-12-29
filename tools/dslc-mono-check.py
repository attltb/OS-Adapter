#!/usr/bin/env python3
"""§dsl-mono — ★**`<>` 가 하나도 안 남는가**를 트리 전체에서 열거한다.

★★단일화의 계약은 하나다:

    자리 레인 proc 의 `<>` 인자에 가능한 조합을 전부 대입해, `<>` 가 **하나도 안 남은**
    몸을 만든다.  컴파일러 본체는 그 치환체 하나를 컴파일한다.

  ∴ 검사도 하나다: 모든 자리 레인 proc × 모든 조합에서 치환체에 «컴파일 인자의 자취» 가
  남아 있으면 **실패**다.  남는 자취는 넷뿐이라 그 넷을 센다:

    · `Is`            — 축 판별이 안 접혔다
    · 축 이름 `Name`  — 대입이 안 됐다
    · `fn(...)` 호출  — 인라인이 안 됐다 (`<>` 를 가진 함수)
    · family 호출     — 멤버 본문이 안 펴졌다
    · `Index` 의 폭   — 상수가 아니다

★표본이 아니라 **열거**다.  `.dsl` 이 늘면 이 게이트도 저절로 커진다.
★그리고 이 게이트가 곧 「컴파일러 본체가 `<>` 를 몰라도 되나」의 판정이다 —
  통과하면 본체에 축 기구가 남아 있을 «이유» 가 없다.
"""
import glob
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from dslc import driver, dslast as A          # noqa: E402
from dslc.mono import Mono                    # noqa: E402
from dslc import layout                       # noqa: E402

DSL_DIR = os.path.normpath(os.path.join(HERE, "..", "src", "guest", "cpu",
                                        "x86", "jit", "dsl"))


def walk(n, hit):
    if isinstance(n, list):
        for x in n:
            walk(x, hit)
        return
    if not isinstance(n, A.Node):
        return
    hit(n)
    for s in A._slots_of(type(n)):
        v = getattr(n, s, None)
        if isinstance(v, list):
            for x in v:
                walk(x, hit)
        elif isinstance(v, A.Node):
            walk(v, hit)
        elif hasattr(v, "stmts"):
            for x in v.stmts:
                walk(x, hit)


def main(argv):
    verbose = "-v" in argv
    nspec = nfile = 0
    bad = []
    # ★배치 — `()` 인수를 캐리어대로 담은 바이트열의 자리 (0단).  아직 아무도
    #   «쓰지» 않는다: 여기서는 「전부 크기를 아는가」를 센다.
    nargs = nbytes = 0
    lmax = 0
    nocarrier = []
    for f in sorted(glob.glob(os.path.join(DSL_DIR, "*.dsl"))):
        try:
            prog, ck, ctr = driver.compile_text(open(f, encoding="utf-8").read(), f)
        except Exception as e:                      # 헤더(자리 레인 proc 0) 는 여기서 걸러진다
            if verbose:
                print("  skip %s (%s)" % (os.path.basename(f), str(e)[:50]))
            continue
        if not prog.place_procs:
            continue
        nfile += 1
        M = Mono(prog)
        fns, fams = set(M.fns), set(M.fams)
        for opname, per in ctr.items():
            op = next(o for o in prog.place_procs if o.name == opname)
            build = {p.name for p in op.params if p.binding == "build"}
            for sp, _c in per:
                nspec += 1
                lbl = "%s %s<%s>" % (os.path.basename(f), opname,
                                     ",".join("%s=%s" % (k, v[2] if v[0] == "fam" else v[1])
                                              for k, v in sorted(sp.bind.items())))
                try:
                    mo = M.op(op, sp.bind)
                except Exception as e:
                    bad.append("%s — 단일화가 터졌다: %s" % (lbl, e))
                    continue
                left = []

                def hit(n):
                    if isinstance(n, A.Is):
                        left.append("축 판별 `is` 가 안 접혔다")
                    if isinstance(n, A.Name) and n.id in build:
                        left.append("축 이름 `%s` 가 남았다" % n.id)
                    if isinstance(n, A.Call) and isinstance(n.fn, A.Name):
                        if n.fn.id in fns:
                            left.append("`fn %s()` 가 안 펴졌다" % n.fn.id)
                        if n.fn.id in build:
                            left.append("family `%s()` 가 안 펴졌다" % n.fn.id)
                    if isinstance(n, A.Index) and not isinstance(n.width, (int, A.IntLit)):
                        left.append("자원 접근의 폭이 상수가 아니다")

                walk(mo.body.stmts, hit)
                for p in mo.params:
                    if not isinstance(p, A.MonoParam):
                        left.append("`()` 인자가 안 접혔다")
                if left:
                    bad.append("%s — %s" % (lbl, " · ".join(sorted(set(left)))))
                    continue
                items, tot = layout.arg_layout(mo, layout.carrier_map(prog))
                nargs += len(items)
                nbytes += tot
                lmax = max(lmax, tot)
                for it in items:
                    if it["size"] is None:
                        nocarrier.append("%s 인수 `%s`: %s" % (
                            lbl, it["name"],
                            ", ".join(fn for (fn, _t, _o, sz) in it["fields"]
                                      if sz is None)))
    for b in bad[:20]:
        sys.stderr.write("dslc-mono: %s\n" % b)
    if len(bad) > 20:
        sys.stderr.write("dslc-mono: … 그 밖 %d\n" % (len(bad) - 20))
    for x in nocarrier[:10]:
        sys.stderr.write("dslc-mono: ★그릇이 없는 인수 — %s\n" % x)
    print("[dslc] §dsl-mono: 치환체 %d/%d 에 «컴파일 인자» 가 안 남았다 (파일 %d)"
          % (nspec - len(bad), nspec, nfile))
    print("[dslc] §dsl-args: `()` 인수 %d 개 · 배치 %d B (한 특수화 최대 %d B) · "
          "그릇 없는 인수 %d" % (nargs, nbytes, lmax, len(nocarrier)))
    return 1 if (bad or nocarrier) else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
