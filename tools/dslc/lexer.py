"""dslc lexer — 게스트 명령 의미론 DSL.

★C 와 «비슷하게» 쓰지 말고, 뜻이 다르면 표기도 다르게 한다 — C 표기를 그대로
물려받으면 C 의 뜻으로 오독된다.  그래서 `return` 은 `fn` 안에서만 쓰고 op 의 이탈이 아니며
(이탈은 `done`/`raise`/암묵 폴트 셋뿐이고 서로 렉시컬하게 갈린다 — RIP 전진 여부가 보여야 한다),
`&&`/`||` 도 없다 — 런타임 조건의 합성은 낱말 `and`/`or` 로 쓴다 (비트 연산과
글자가 달라야 눈으로 갈린다).  빌드 시점 «함의» 는 이름 붙인 술어로 쓴다.
"""

import re


class DslError(Exception):
    """소스 위치를 들고 다니는 컴파일 에러."""

    def __init__(self, msg, tok=None, where=None):
        self.msg = msg
        self.where = where or (tok.where() if tok is not None else "<?>")
        super().__init__("%s: %s" % (self.where, msg))


KEYWORDS = {
    "family", "fn", "let", "var", "if", "else",
    "done", "again", "raise", "commit", "undef", "writes_back", "value",
    "true", "false",
    # «자리» 축 · 의존 축 · fn
    "axis", "place", "is", "return",
    # `not` 은 `is not` 을 위해서다 — 부정을 `!` 로 쓰면 「축 값 판별」이 「불리언
    # 부정」처럼 보인다(뜻이 다르면 표기도 다르게).
    # ★`import` 는 «키워드로 남긴다» — 옛 표면을 만나면 조용히 「알 수 없는 이름」이
    #   아니라 **이관 안내로** 거절해야 한다 (parser.import_).
    "import", "not",
    # ★§proc (docs/cpu/dsl/DESIGN-PROC.md) — DSL 로 쓰고 호스트 루틴으로 구워지는 «겹»(`proc`),
    #   그것이 부르는 C 잎의 선언(`leaf` … `nofile`), 「잎이 이미 폴트를 적었다 — 실패로
    #   돌아간다」(`fail`).
    "proc", "leaf", "nofile", "fail",
    # ★§res-dup ④ — `join <포인터>;`: proc 이 «빠른 길 자리» 로 돌아간다 (상태 1 · RSI = 호스트 포인터).
    #   부른 자리는 그 포인터로 본문 A 를 다시 탄다 — 느린 길이 RAM 으로 풀린 경우의 출구.
    "join",
    # ★§dev-direct — `proc … direct { … }`: 셸 없이 자리가 «직접» 부르는 proc.  실패가 없고(`fail`·`raise`·`join`
    #   금지), 스스로 스택을 맞추고 집 셋과 (축 `vars` 가 LIVE 면) 부른 쪽 var 를 지킨다.
    "direct",
    # ★런타임 «그릇» 대응표 — 언어의 타입이 아니라 컴파일러가
    #   C 쪽과 통신하려고 쓰는 정보다.  그래서 `type` 과 낱말을 나눈다.
    "carrier",
    # ★★`and`/`or` 는 **키워드가 아니다** — 둘 다 x86 니모닉이고 `alu2.dsl` 의
    #   family 멤버 이름이다(`or { d = d | s; }`).  조건 합성 연산자로 쓰되
    #   **문맥 키워드**로 둔다: 파서가 «이항 연산자 자리» 에서만 그렇게 읽는다
    #   (parser.lor/land).  멤버 이름은 선언·호출 자리에만 오므로 안 부딪힌다.
    # ★«구멍을 시그니처로».  `import` 대신 구멍이 본문에 숨지 않고 파라미터로
    #   선다.  `type` 은 빌드 상수에 의존하는 **레코드 타입 함수**이고 필드마다
    #   가드가 붙는다 (예: `b is not NONE` 일 때만 있는 필드).
    "type",
    # ★헤더 분리.  `operand`/`opnd_kind` 같은 공용 선언을 파일마다 사본으로 두면
    #   프리미티브를 `type` 으로 내릴 때 그 중복이 폭발한다.  ∴ 한 곳에 두고 include 한다.
    "include",
    # ★이름 있는 «빌드 상수» — 플래그 비트처럼 표가 언어 밖에 있으면 안 되는 것.
    "const",
    # ★«자리가 움직인다» (문자열 명령).  전진은 계산의 결과를 되쓰는 것이 아니라
    #   자리 자신의 성질이라 문장으로 적는다: `advance <자리> by <식>;`
    "advance", "by",
    # ★★«해결된 런» 이 일급 값이다.
    #   `token t = elems(<자리>, <요청>);` · `for e in t { … }` · `t.count`
    #   ★요점은 **`count` 가 요청보다 짧을 수 있다**는 것이다: 페이지 경계와 주소
    #   크기 랩을 **토큰 생성자가 소유**하므로, 그 부류의 결함(stoswrap)이 본문에서
    #   표현 불가능해진다.  본문은 n ≥ 1 이면 무엇이든 옳아야 한다.
    "token", "elems", "for", "in", "while",
}

# 두 글자 기호를 먼저 — 최장 일치.
PUNCT = [
    "==", "!=", "<=", ">=", "<<", ">>",
    "<", ">", "(", ")", "{", "}", "[", "]",
    ",", ";", ":", "=", ".", "+", "-", "*", "/", "%",
    "&", "|", "^", "~", "!", "#",
    "?",                       # ★그릇 표의 «없을 수 있다»
]

_IDENT = re.compile(r"[A-Za-z_][A-Za-z_0-9]*")
_NUM = re.compile(r"0[xX][0-9a-fA-F]+|[0-9]+")


class Tok:
    __slots__ = ("kind", "text", "line", "col", "src")

    def __init__(self, kind, text, line, col, src):
        self.kind = kind          # 'ident' | 'kw' | 'int' | 'punct' | 'eof'
        self.text = text
        self.line = line
        self.col = col
        self.src = src

    def where(self):
        return "%s:%d:%d" % (self.src, self.line, self.col)

    def __repr__(self):
        return "Tok(%s,%r,%s)" % (self.kind, self.text, self.where())


def lex(text, src="<dsl>"):
    toks = []
    i, line, bol = 0, 1, 0
    n = len(text)
    while i < n:
        ch = text[i]
        if ch == "\n":
            line += 1
            i += 1
            bol = i
            continue
        if ch in " \t\r":
            i += 1
            continue
        col = i - bol + 1
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = n if j < 0 else j
            continue
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            if j < 0:
                raise DslError("닫히지 않은 블록 주석", where="%s:%d:%d" % (src, line, col))
            line += text.count("\n", i, j)
            bol = text.rfind("\n", i, j) + 1
            i = j + 2
            continue
        m = _NUM.match(text, i)
        if text[i] == '"':                      # ★문자열 — `include "…";` 의 경로
            j = text.find('"', i + 1)
            if j < 0:
                raise DslError("따옴표가 안 닫혔다", Tok("str", "", line, col, src))
            toks.append(Tok("str", text[i + 1:j], line, col, src))
            i = j + 1                            # col 은 루프 머리에서 다시 센다
            continue
        if m:
            toks.append(Tok("int", m.group(0), line, col, src))
            i = m.end()
            continue
        m = _IDENT.match(text, i)
        if m:
            w = m.group(0)
            toks.append(Tok("kw" if w in KEYWORDS else "ident", w, line, col, src))
            i = m.end()
            continue
        for p in PUNCT:
            if text.startswith(p, i):
                toks.append(Tok("punct", p, line, col, src))
                i += len(p)
                break
        else:
            raise DslError("알 수 없는 문자 %r" % ch, where="%s:%d:%d" % (src, line, col))
    toks.append(Tok("eof", "", line, i - bol + 1, src))
    return toks
