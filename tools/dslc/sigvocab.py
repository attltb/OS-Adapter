"""시그니처 어휘 — «필드 이름»과 «그릇 타입 이름»에 번호를 매긴다.

★★어휘의 **소유자는 이 두 헤더**다: `types.dsl`(그릇 표)와 `prelude.dsl`(소괄호
  인자의 레코드 타입).  `prog` 에서 모으면 안 된다 — 족마다 `include` 가 달라
  (`sx`·`string`·`offset` 은 prelude 를 안 읽는다) **같은 이름이 파일마다 다른
  번호**가 되고, 그건 조용히 틀린다.  실측으로 9 개짜리와 5 개짜리 두 어휘가
  나왔고 `index`·`shift` 의 번호가 갈렸다.

∴ 산출물도 **파일 하나**다 (`build/dsl_sigvocab.inc`) — 족마다 `#ifndef` 로 같은
  블록을 다시 찍으면 「같은가」를 게이트로 물어야 하는데, 소유자가 하나면 물을
  것이 없다.

번호는 **이름 사전순 + 1** 이고 0 은 «선언 없음» 이다 ([[nothing_and_failure_must_not_share_a_value]]).
"""
import os

#: 어휘를 소유하는 헤더.  Makefile 의 `DSL_PRELUDE` 가 이 둘을 전 족의 전제로 건다.
VOCAB_FILES = ("types.dsl", "prelude.dsl")


def collect_places(dsl_dir):
    """`reg_slot` 으로 첨자하는 «자리» 들 → [(이름, 폭)] (선언 순서).

    ★★값 구멍의 `SLOT` 레시피가 재료로 «색인 + 자리» 를 받는 이유가 여기 있다:
      `place GPR<w>[reg_slot]` 의 **색인 공간이 `w` 에 딸린다** (`GPR<1>[4]` 는 AH,
      `GPR<4>[4]` 는 ESP).  ∴ 색인 하나로는 자리가 안 정해진다.
    ★★그리고 이것이 「왜 `w` 만 특권을 갖나」에 대한 답이다 — **특권이 없다**.
      남는 것은 «축» 이 아니라 **자리**이고, 자리는 `places.dsl` 이 선언하는 일급
      개념이다.  `f`·`dk`·`sk` 가 안 남는 것은 그것들이 어떤 구멍의 재료도 아니기
      때문이지 `w` 가 특별해서가 아니다.
    ★폭이 굳은 자리(`SEG<2>`)는 그 하나만, 폭을 인수로 받는 자리(`GPR<w>`)는
      폭마다 하나씩 선다."""
    from .parser import parse
    from .driver import _resolve_includes
    from .check import WIDTHS
    full = os.path.join(dsl_dir, "prelude.dsl")
    pg = _resolve_includes(parse(open(full, encoding="utf-8").read(), full), full)
    out = []
    for pl in (pg.places or []):
        if pl.idx != "reg_slot" or pl.segidx is not None:
            continue                       # 자원 «자리» 로 첨자하는 것만
        if pl.wfix is not None:
            out.append((pl.name, pl.wfix))
        else:
            out.extend((pl.name, w) for w in WIDTHS)
    return out


def collect(dsl_dir):
    """(필드 이름들, 그릇 타입 이름들, 필드→그릇) — 앞 둘은 사전순.

    ★★셋째 — 「이 필드는 어느 그릇으로 실려 오나」는 선언에 이미 있다 —
      `opnd` 의 `reg: reg_slot`, `offset` 의 `base: reg_slot`.
    ★한 필드가 두 타입으로 선언되면 **멈춘다** — 그 어긋남을 표로 접으면 어느
      쪽이 이겼는지가 조용해진다."""
    from .parser import parse
    from .driver import _resolve_includes
    flds, tys, f2t = set(), set(), {}
    def _note(fl, where):
        flds.add(fl.name)
        tn = getattr(fl, "type_name", None)
        if not tn:
            return
        if fl.name in f2t and f2t[fl.name] != tn:
            raise SystemExit(
                "dslc/sigvocab: 필드 `%s` 가 두 그릇으로 선언됐다 — `%s` (%s) vs `%s`"
                % (fl.name, f2t[fl.name], where, tn))
        f2t[fl.name] = tn
    # ★★«레코드가 아닌» 소괄호 인자의 필드 이름 (S5 ④b).  그런 인자는 성분이
    #   **자기 하나**뿐이라 이름 붙일 «안쪽» 이 없다 — `seg_num` 처럼 같은 그릇을
    #   쓰는 레코드 필드가 있으면 그것을 쓰고(`SIG_T2F`), 없으면 이 이름이 받는다.
    # ★컴파일러가 소유하는 이름이다 (`JED_FLD_NONE` 과 같은 자리) — 그릇 이름을
    #   그대로 필드로 올리면 어휘가 그릇 수만큼 부풀고, 「필드」와 「그릇」이라는
    #   두 층이 섞인다.
    SELF_FLD = "self"
    flds.add(SELF_FLD)
    for nm in VOCAB_FILES:
        full = os.path.join(dsl_dir, nm)
        pg = _resolve_includes(parse(open(full, encoding="utf-8").read(), full), full)
        for t in pg.types:
            for fl in (getattr(t, "fields", None) or []):
                _note(fl, "type %s" % getattr(t, "name", "?"))
        for c in pg.carriers:
            tys.add(c.name)
            for fl in (c.fields or []):
                _note(fl, "carrier %s" % c.name)
    return sorted(flds), sorted(tys), f2t


def _mac(prefix, name):
    return "%s%s" % (prefix, name.upper())


def emit(dsl_dir):
    flds, tys, f2t = collect(dsl_dir)
    # ★그릇의 크기 — `types.dsl` 의 `carrier` 선언에서 «산술로» 나온다.
    from . import layout as _L
    from .parser import parse as _parse
    from .driver import _resolve_includes as _ri
    _full = os.path.join(dsl_dir, "types.dsl")
    _pg = _ri(_parse(open(_full, encoding="utf-8").read(), _full), _full)
    _cm = _L.carrier_map(_pg)
    tsz = {t: _L.carrier_size(_cm, t) for t in tys}
    cfld = {t: _L.carrier_fields(_cm, t) for t in tys}
    o = []
    w = o.append
    w("/* ─────────────────────────────────────────────────────────────────────")
    w(" * 자동 생성 — tools/dslc/sigvocab.py.  손으로 고치지 마라.")
    w(" *")
    w(" * ★시그니처 어휘 — 조각의 «입력 선언»(`vars`)이 쓰는 번호.")
    w(" *   소유자는 `dsl/types.dsl`(그릇)과 `dsl/prelude.dsl`(레코드 타입) **둘뿐**이다.")
    w(" *   족마다 include 가 달라서 족별로 매기면 번호가 갈린다 — 그래서 파일 하나다.")
    w(" * ★0 = «선언 없음».  손으로 만든 카탈로그(EA)처럼 DSL 어휘로 아직 못 적는")
    w(" *   자리가 그 값을 쓰고, 게이트가 그것을 «따로 센다».")
    w(" * ───────────────────────────────────────────────────────────────────── */")
    w("#ifndef DSL_SIGVOCAB_INC")
    w("#define DSL_SIGVOCAB_INC")
    w("")
    w("#define JED_FLD_NONE 0u")
    for i, n in enumerate(flds):
        w("#define %-20s %2uu" % (_mac("JED_FLD_", n), i + 1))
    w("#define JED_FLD_N %uu" % (len(flds) + 1))
    w("")
    w("#define JED_TY_NONE 0u")
    for i, n in enumerate(tys):
        w("#define %-20s %2uu" % (_mac("JED_TY_", n), i + 1))
    w("#define JED_TY_N %uu" % (len(tys) + 1))
    w("")
    w("/* 진단용 이름 — 게이트가 어긋난 자리를 «이름» 으로 말한다. */")
    w("static const char *const g_jed_fld_name[JED_FLD_N] = {")
    w('    "-", %s };' % ", ".join('"%s"' % n for n in flds))
    w("static const char *const g_jed_ty_name[JED_TY_N] = {")
    w('    "-", %s };' % ", ".join('"%s"' % n for n in tys))
    w("")
    w("/* ★★F — 「이 필드는 어느 **그릇**으로 실려 오나」 (2026-09-07).")
    w(" *   선언에 이미 있는 사실이다 (`opnd` 의 `reg: reg_slot`, `offset` 의")
    w(" *   `base: reg_slot`).  조립기가 손으로 베껴 갖고 있던 것을 여기서 낸다 —")
    w(" *   타입이 늘거나 필드가 늘어도 그릇이 저절로 따라온다.")
    w(" * ★그릇이 «아닌» 타입으로 선언된 필드(`a32: bool`)는 0 이다 — 「어휘에")
    w(" *   아직 없다」와 「틀렸다」를 한 값으로 보지 않으려고, 읽는 쪽이 그것을")
    w(" *   **따로 센다**. */")
    w("/* ★★이 필드는 «디코드에서» 오나 (S5 ④b).")
    w(" *   1 — 디코더의 판단에서 값이 나온다.  경계 표(`jed_field_from_lop`)에")
    w(" *       규칙이 **있어야 한다** (게이트 `§dsl-fieldmap` 이 그것을 센다).")
    w(" *   0 — **호출처**가 주는 값이다 (`self` — 레코드가 아닌 소괄호 인자의")
    w(" *       «자기 하나»; `want: run_len` 이 그 예다).  디코드에 그 값이 없으므로")
    w(" *       규칙이 없는 것이 **맞다** — 게이트가 그것을 따로 센다.")
    w(" * ★이 구분을 읽는 쪽에 두면(이름을 하드코딩) 어휘가 늘 때 조용히 낡는다.")
    w(" *   어휘의 소유자가 낸다. */")
    w("static const UINT8 g_jed_fld_decoded[JED_FLD_N] = {")
    w("    0u, %s };" % ", ".join("0u" if n == "self" else "1u" for n in flds))
    w("")
    w("static const UINT8 g_jed_fld_carrier[JED_FLD_N] = {")
    row = ["JED_TY_NONE"]
    for n in flds:
        t = f2t.get(n)
        row.append(_mac("JED_TY_", t) if t in tys else "JED_TY_NONE")
    w("    %s };" % ", ".join(row))
    w("")
    w("/* ★★그릇의 «크기» — 인수 바이트열의 배치가 여기서 나온다 (선언대로 그릇에 담는다).")
    w(" *   `types.dsl` 의 `carrier` 선언이 유일한 출처이고, 복합 그릇은 필드의")
    w(" *   합이다 (담기가 **빽빽**하므로 정렬 패딩이 없다).")
    w(" * ★크기를 모르는 타입은 0 이다 — 「어휘에 없다」와 「0 바이트」를 한 값으로")
    w(" *   보지 않으려고, 읽는 쪽이 그것을 따로 센다. */")
    w("static const UINT8 g_jed_ty_size[JED_TY_N] = {")
    w("    0u, %s };" % ", ".join("%du" % (tsz.get(t) or 0) for t in tys))
    w("")
    w("/* ★★복합 그릇의 «안» — 선언 순서로 **빽빽이**, 한 층 아래에 같은")
    w(" *   규칙이 선다.  `offset` = base@0(1) index@1(1) shift@2(1) disp@3(4) a32@7(1).")
    w(" * ★이것이 「EA 조각이 `offset` 안을 어떻게 푸나」의 **유일한 출처**다 —")
    w(" *   손으로 베낀 표가 여기서 나온다.")
    w(" * ★`ty` 가 0 인 필드가 있다 (`a32: bool`) — `bool` 이 그릇 어휘에 없어서다.")
    w(" *   크기는 안다(1) 이므로 배치는 성립하고, 읽는 쪽이 그 0 을 따로 센다. */")
    w("typedef struct { UINT8 fld, ty, off, size; } jed_cfield_t;")
    rows, at, k = [], [0], 0
    for t in tys:
        fs = cfld.get(t) or []
        for (fn, ft, off, sz) in fs:
            rows.append("{ %s, %s, %du, %du }"
                        % (_mac("JED_FLD_", fn),
                           _mac("JED_TY_", ft) if ft in tys else "JED_TY_NONE",
                           off, sz))
            k += 1
        at.append(k)
    w("static const jed_cfield_t g_jed_cfield[%d] = { %s };"
      % (max(len(rows), 1), ", ".join(rows) or "{ 0u, 0u, 0u, 0u }"))
    w("/* 타입 → 그 필드들의 시작 첨자.  [t], [t+1) 이 그 타입의 구간이다. */")
    w("static const UINT8 g_jed_cfield_at[JED_TY_N + 1] = {")
    w("    0u, %s };" % ", ".join("%du" % x for x in at))
    w("")
    # ── ★★자리 어휘 — 값 구멍의 `SLOT` 재료 (2026-09-07) ──────────────────
    plcs = collect_places(dsl_dir)
    w("")
    w("/* ★★«자리» 어휘 — `places.dsl` 이 유일한 출처다.")
    w(" *")
    w(" * 값 구멍의 `SLOT` 레시피는 재료가 **둘**이다: 색인과 **그 색인이 사는 자리**.")
    w(" * `place GPR<w>[reg_slot]` 의 색인 공간이 `w` 에 딸리기 때문이다 —")
    w(" * `GPR<1>[4]` 은 AH 고 `GPR<4>[4]` 는 ESP 다.  색인 하나로는 안 닫힌다.")
    w(" * ★이것은 「컴파일 인수 `w` 를 특별히 저장한다」가 **아니다**.  남는 것은")
    w(" *   축이 아니라 «자리» 이고, 자리는 언어가 선언하는 일급 개념이다.")
    w(" *   `f`·`dk`·`sk` 가 안 남는 것은 그것들이 어떤 구멍의 재료도 아니어서다.")
    w(" * ★규칙(어느 자원의 어느 자리인가)은 **호스트**가 안다 — 여기는 이름과")
    w(" *   번호까지다 (자원 레이아웃은 링커 어휘가 아니다). */")
    w("#define JED_PLC_NONE 0u")
    for i, (nm, wd) in enumerate(plcs):
        w("#define JED_PLC_%-8s %uu" % ("%s%d" % (nm, wd), i + 1))
    w("#define JED_PLC_N %uu" % (len(plcs) + 1))
    w('static const char *const g_jed_plc_name[JED_PLC_N] = {')
    w('    "-", %s };' % ", ".join('"%s<%d>"' % (nm, wd) for nm, wd in plcs))
    w("/* 그 자리의 «폭» — 색인 해석에 든다 (`GPR<1>` 의 4..7 이 AH/CH/DH/BH). */")
    w("static const UINT8 g_jed_plc_w[JED_PLC_N] = {")
    w("    0u, %s };" % ", ".join("%uu" % wd for _, wd in plcs))
    w("")
    w("#endif /* DSL_SIGVOCAB_INC */")
    return "\n".join(o) + "\n"
