#!/usr/bin/env python3
"""tools/qmpc.py — QMP 한 줄 클라이언트 (벤치 대조 축 qkvm · qtcg 용).

  qmpc.py <소켓> <명령> [JSON 인자]      → 응답의 return 을 JSON 으로 출력 (error 면 종료 코드 1)
  qmpc.py <소켓> vcpu-tids                → vCPU 스레드 id 들 (query-cpus-fast 의 thread-id)
  qmpc.py <소켓> key <qcode>              → send-key 를 0.3 s 누름 (bench-app 의 hold 와 같은 길이)
  qmpc.py <소켓> shot <out.png>           → screendump (PPM) → PNG
  qmpc.py <소켓> type <문자열>             → 글자마다 send-key (영문 · 숫자 · 기호 일부 · 대문자는 shift)
  qmpc.py <소켓> combo <qcode+qcode...>    → 함께 누름 (예: meta_l+r)
"""
import json, os, socket, sys, tempfile

def conn(path):
    s = socket.socket(socket.AF_UNIX); s.settimeout(30); s.connect(path)
    f = s.makefile("rw"); f.readline()
    def cmd(c, a=None):
        f.write(json.dumps({"execute": c, **({"arguments": a} if a is not None else {})}) + "\n"); f.flush()
        while True:
            r = json.loads(f.readline())
            if "return" in r or "error" in r:
                return r
    cmd("qmp_capabilities")
    return cmd

def main():
    sock, c = sys.argv[1], sys.argv[2]
    cmd = conn(sock)
    if c == "vcpu-tids":
        r = cmd("query-cpus-fast")
        print(" ".join(str(x["thread-id"]) for x in r["return"])); return 0
    if c == "type":
        import time
        SYM = {" ": "spc", ":": ("shift", "semicolon"), "\\": "backslash", ".": "dot", "-": "minus", "/": "slash",
               "_": ("shift", "minus"), "=": "equal", '"': ("shift", "apostrophe"), "%": ("shift", "5"), ",": "comma",
               "&": ("shift", "7"), ">": ("shift", "dot"), "(": ("shift", "9"), ")": ("shift", "0"), "@": ("shift", "2"), "\n": "ret"}
        for ch in sys.argv[3]:
            if ch.isalpha(): k = ("shift", ch.lower()) if ch.isupper() else ch
            elif ch.isdigit(): k = ch
            else: k = SYM[ch]
            ks = k if isinstance(k, tuple) else (k,)
            r = cmd("send-key", {"keys": [{"type": "qcode", "data": x} for x in ks], "hold-time": 40})
            time.sleep(0.06)
        print("{}"); return 0
    if c == "combo":
        r = cmd("send-key", {"keys": [{"type": "qcode", "data": x} for x in sys.argv[3].split("+")], "hold-time": 150})
    elif c == "key":
        r = cmd("send-key", {"keys": [{"type": "qcode", "data": sys.argv[3]}], "hold-time": 300})
    elif c == "shot":
        fd, ppm = tempfile.mkstemp(suffix=".ppm"); os.close(fd)
        r = cmd("screendump", {"filename": ppm})
        if "return" in r:
            from PIL import Image
            Image.open(ppm).save(sys.argv[3])
        os.unlink(ppm)
    else:
        r = cmd(c, json.loads(sys.argv[3]) if len(sys.argv) > 3 else None)
    if "error" in r:
        print(json.dumps(r["error"]), file=sys.stderr); return 1
    print(json.dumps(r["return"])); return 0

if __name__ == "__main__":
    sys.exit(main())
