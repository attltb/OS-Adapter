#!/usr/bin/env python3
"""tools/dslc.py — 게스트 명령 의미론 DSL 컴파일러.

  tools/dslc.py <source.dsl> [--out-emit FILE] [--out-sigvocab FILE] [--check-only]

언어: docs/cpu/dsl/LANGUAGE.md · 구조: docs/cpu/dsl/ARCHITECTURE.md
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dslc.driver import main            # noqa: E402

if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
