#!/usr/bin/env python3
"""
tools/gen_dslcover.py — testcpu 의 «유도 폼» (꼬리표 `d_*`).

목록은 `tools/dslcover_forms.py` 에 고정돼 있다.  `gen-testcpu.py` 가 이 모듈을 import 해 CATALOG 에 덧붙인다.

사용:  from gen_dslcover import dsl_forms; CATALOG += dsl_forms(Form)
"""
import os, sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dslcover_forms import FORMS   # noqa: E402


def dsl_forms(Form):
    """gen-testcpu.py 가 부른다 — Form 객체 목록."""
    return [Form(tag, cls, enc, asm=asm, expect=None, undef=undef, rnd=rnd, mn=mn, asm32=asm32)
            for (tag, cls, enc, asm, undef, rnd, mn, asm32) in FORMS]


if __name__ == "__main__":
    print("유도 폼 %d" % len(FORMS))
