"""배치(layout) — `()` 소괄호 인수를 **캐리어대로 담은 바이트열**의 자리.

★★인자 전달 모델의 유일한 규칙:

    선언대로 캐리어로 담고, 오프셋은 **계약에서 뽑는다**.

  경우 분석이 없다.

★담기는 **빽빽하다**(정렬 없음).  그래야 오프셋이 캐리어 선언에서 **산술로** 나오고
  「패딩 규칙」이라는 또 하나의 «어딘가에 적힌 사실» 이 안 생긴다.  읽는 쪽은
  `memcpy` 로 꺼낸다 (UB 없이).
★타입이 «없는» 인수(`_`)는 **0 바이트**를 차지하되 번호는 민다 — 「인코딩에 그
  피연산자가 있는데 본문이 안 쓴다」가 그 표기의 뜻이다.
"""

from .lexer import DslError

# 캐리어 원시 타입의 크기.  ★여기 말고는 크기를 적는 곳이 없다.
PRIM_SIZE = {"u8": 1, "u16": 2, "u32": 4, "i32": 4, "bool": 1}


def carrier_map(prog):
    return {c.name: c for c in getattr(prog, "carriers", [])}


def carrier_size(cm, tyname, seen=None):
    """캐리어 하나의 바이트 수.  복합이면 필드의 «합» 이다 (빽빽하므로)."""
    # ★원시 타입 이름이 필드 타입에 **직접** 올 수 있다 (`a32: bool`) — 그릇 선언을
    #   한 겹 더 두지 않는다.  크기는 여기 한 표가 안다.
    if tyname in PRIM_SIZE:
        return PRIM_SIZE[tyname]
    c = cm.get(tyname)
    if c is None:
        return None                      # 그릇이 없다 — 부르는 쪽이 이름으로 말한다
    if c.prim is not None:
        n = PRIM_SIZE.get(c.prim)
        if n is None:
            raise DslError("모르는 캐리어 원시 타입 `%s`" % c.prim, c.tok)
        return n
    seen = seen or set()
    if tyname in seen:
        raise DslError("캐리어 `%s` 가 자기를 품는다" % tyname, c.tok)
    seen = seen | {tyname}
    tot = 0
    for f in c.fields or []:
        n = carrier_size(cm, f.type_name, seen)
        if n is None:
            return None
        tot += n
    return tot


def carrier_fields(cm, tyname):
    """복합 그릇의 «안» → [(필드, 타입, 오프셋, 크기)].  원시면 None.

    ★같은 규칙이 한 층 아래에 그대로 선다: **선언 순서로 빽빽이**.  그래서
      `offset` 은 base@0(1) index@1(1) shift@2(1) disp@3(4) a32@7(1) 이다.
    ★`dsl_sigvocab.inc` 의 복합 그릇 표가 여기서 나온다."""
    c = cm.get(tyname)
    if c is None or c.prim is not None:
        return None
    out, off = [], 0
    for f in c.fields or []:
        n = carrier_size(cm, f.type_name)
        if n is None:
            raise DslError("그릇 `%s` 의 필드 `%s: %s` 에 크기가 없다"
                           % (tyname, f.name, f.type_name), c.tok)
        out.append((f.name, f.type_name, off, n))
        off += n
    return out


def arg_layout(mono_op, cm):
    """치환체의 `()` 인수 배치 → (항목 목록, 총 바이트).

    항목 = dict(arg=번호, name=이름, off=시작, size=크기,
                fields=[(필드 이름, 캐리어 타입, 오프셋, 크기)])
    ★크기를 모르는 필드가 있으면 그 항목의 `size` 가 None 이다 — **거절이 아니라
      보고**다 (0단은 재는 단계다).  ★부르는 쪽이 그 이름을 세어 말한다."""
    out, off = [], 0
    for i, p in enumerate(mono_op.params):
        flds, base, ok = [], off, True
        for (fname, tyname) in (p.fields or []):
            n = carrier_size(cm, tyname)
            if n is None:
                ok = False
                flds.append((fname, tyname, None, None))
                continue
            flds.append((fname, tyname, off, n))
            off += n
        out.append(dict(arg=i, name=p.name, off=base,
                        size=(off - base) if ok else None, fields=flds))
    return out, off
