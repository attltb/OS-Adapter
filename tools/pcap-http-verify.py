#!/usr/bin/env python3
"""pcap-http-verify.py — R9 판정자.  NET_PCAP 이 뜬 전선에서 HTTP 스트림을
재조립해 **게스트가 실제로 가져간 바이트**를 원본과 대조한다.

왜 이게 판정자인가:
- 화면(IE 가 그린 그림)은 확인용이다.  「그려졌다」는 «전부 왔다» 와 다른 말이고,
  잘린 JPEG 도 절반은 그려진다.
- 서버 로그의 `200` 도 판정이 아니다 — 서버가 보냈다는 뜻이지 게스트가 받았다는
  뜻이 아니다.  중간에서 떨어진 것은 서버 로그에 안 남는다.
- 판정은 **Content-Length ↔ 재조립된 본문 길이 ↔ 원본 파일 크기** 세 값의 일치다.
  세 번째가 있어서 오라클 없이 절대 기준이 된다
  ([[feedback_absolute_ground_truth_beats_oracle_diff]]).

    tools/pcap-http-verify.py /tmp/r9.pcap [--www build/r9-www] [-v]

출력의 마지막 줄이 판정이다.  덤으로 세 가지를 같이 뱉는다:
  * `sub-60B frames` — 60바이트 미만 프레임 수.  실 이더넷 구간에는 그런 프레임이
    없다(보내는 MAC 이 패딩한다).  0 이 아니면 백엔드가 규격 하한을 안 지킨 것이고,
    카드는 그걸 runt 로 버리는 게 맞다 — `src/host/net_slirp.c` §net-minframe.
  * `gap` — 재조립에 구멍.  전선에서 잃은 것.
  * `dup_segments` — 재전송.  손실이 0 인데 재전송이 있으면 «게스트가 제때 ACK 을
    못 했다» 는 뜻이고, 그건 보통 게스트가 바쁜 것이지 우리 결함이 아니다.
"""
import collections
import os
import struct
import sys


SERVER_PORTS = (80, 8000, 8080)


def frames(path):
    d = open(path, "rb").read()
    if len(d) < 24:
        return
    off = 24
    while off + 16 <= len(d):
        ts, tu, incl, orig = struct.unpack("<IIII", d[off:off + 16])
        off += 16
        yield ts + tu / 1e6, d[off:off + incl], incl
        off += incl


def main():
    argv = sys.argv[1:]
    verbose = "-v" in argv
    argv = [a for a in argv if a != "-v"]
    if not argv:
        print(__doc__)
        return 2
    pcap = argv[0]
    www = None
    if "--www" in argv:
        www = argv[argv.index("--www") + 1]
    exp = {}
    if www and os.path.isdir(www):
        exp = {f: os.path.getsize(os.path.join(www, f)) for f in os.listdir(www)}

    streams = collections.defaultdict(dict)     # guest port -> {seq: payload}
    reqs = collections.defaultdict(bytes)       # guest port -> request bytes
    nframes = nshort = dup = 0
    conflicts = []

    for _t, pkt, incl in frames(pcap):
        nframes += 1
        if incl < 60:
            nshort += 1
        if len(pkt) < 34 or struct.unpack(">H", pkt[12:14])[0] != 0x0800:
            continue
        ip = pkt[14:]
        if ip[9] != 6:                          # TCP only
            continue
        ihl = (ip[0] & 0xF) * 4
        # ★프레임 길이가 아니라 IP total length 를 쓴다 — 이더넷 패딩(60바이트 하한)을
        # 페이로드로 세면 짧은 세그먼트마다 몇 바이트씩 유령 데이터가 붙는다.
        tot = struct.unpack(">H", ip[2:4])[0]
        sp, dp = struct.unpack(">HH", ip[ihl:ihl + 4])
        seq = struct.unpack(">I", ip[ihl + 4:ihl + 8])[0]
        doff = (ip[ihl + 12] >> 4) * 4
        plen = tot - ihl - doff
        if plen <= 0:
            continue
        pay = ip[ihl + doff:ihl + doff + plen]
        if sp in SERVER_PORTS:          # 서버 → 게스트: 게스트 포트로 스트림을 묶는다
            st = streams[dp]
            if seq in st:
                dup += 1
                if st[seq] != pay:
                    conflicts.append((dp, seq))
            st[seq] = pay
        elif dp in SERVER_PORTS:        # 게스트 → 서버: 요청 줄을 얻으려고만 모은다
            reqs[sp] += pay

    ok = True
    nbytes = 0
    unjudged = []
    for port, st in sorted(streams.items()):
        keys = sorted(st)
        if not keys:
            continue
        base = keys[0]
        buf = bytearray()
        for k in keys:
            idx, seg = k - base, st[k]
            if idx < len(buf):                  # overlap — 재전송/부분 겹침
                head = seg[:max(0, len(buf) - idx)]
                if bytes(buf[idx:idx + len(head)]) != head:
                    print("!! overlap mismatch port %d" % port)
                    ok = False
                if idx + len(seg) > len(buf):
                    buf[idx:] = seg
            elif idx == len(buf):
                buf += seg
            else:
                print("!! GAP port %d at %d (have %d)" % (port, idx, len(buf)))
                ok = False
                buf += b"\0" * (idx - len(buf)) + seg
        line = reqs[port].split(b"\r\n")[0].decode("latin1") if port in reqs else "?"
        parts = buf.split(b"\r\n\r\n", 1)
        hdr = parts[0].decode("latin1", "replace")
        body = len(parts[1]) if len(parts) > 1 else 0
        clen = next((int(l.split(":")[1]) for l in hdr.split("\r\n")
                     if l.lower().startswith("content-length:")), None)
        name = line.split(" ")[1].lstrip("/") if " " in line else "?"
        want = exp.get(name)
        if clen is None:
            # ★Content-Length 가 없으면 본문 끝은 «연결 종료» 가 정한다(HTTP/1.0 스타일,
            #   실제로 example.com 이 그렇게 답한다).  그런 스트림은 길이로 판정할 수
            #   없으니 **판정 불가로 세고 넘긴다** — 판정 못 하는 것을 DEFECT 라 부르면
            #   도구가 거짓말을 한다.
            unjudged.append((port, line, body))
            nbytes += body
            continue
        good = body == clen and (want is None or clen == want)
        if not good:
            ok = False
        if verbose or not good:
            print("port %5d %-34s body=%8d content-length=%s expected=%s %s"
                  % (port, line, body, clen, want, "OK" if good else "MISMATCH"))
        nbytes += body

    for port, line, body in unjudged:
        print("port %5d %-34s body=%8d  (Content-Length 없음 — 길이 판정 불가)"
              % (port, line, body))
    print("frames=%d sub-60B=%d streams=%d body_bytes=%d (%.2f MB) dup_segments=%d"
          % (nframes, nshort, len(streams), nbytes, nbytes / 1048576.0, dup))
    if conflicts:
        print("!! conflicting retransmits:", conflicts[:8])
        ok = False
    # ★60바이트 미만이 전선에 있으면 그 자체가 결함이다.  실 MAC 이 패딩하므로 실
    #   구간엔 없고, 우리 카드는 그걸 runt 로 버리는 게 맞다 — 즉 이 수가 0 이 아니면
    #   TCP 가 붙다 말고, 증상은 「연결 중」에서 굳는 것으로 나온다(2026-08-22 실측).
    if nshort:
        print("!! %d sub-60B frames on the wire — 백엔드가 이더넷 하한을 안 지킨다 "
              "(src/host/net_slirp.c §net-minframe)" % nshort)
        ok = False
    # ★판정에 이빨을 남긴다: 스트림이 하나도 없으면 그건 통과가 아니라 «잰 게 없다».
    #   빈 pcap 이 PASS 로 읽히면 이 도구는 아무것도 안 지킨다.
    if not streams:
        print("VERDICT: NO HTTP STREAMS IN PCAP — 판정 불가(측정이 안 된 것)")
        return 2
    judged = len(streams) - len(unjudged)
    if not ok:
        print("VERDICT: DEFECT")
        return 1
    print("VERDICT: %d/%d STREAMS BYTE-COMPLETE%s"
          % (judged, len(streams),
             " (%d unjudgeable)" % len(unjudged) if unjudged else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
