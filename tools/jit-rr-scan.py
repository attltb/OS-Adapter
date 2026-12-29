#!/usr/bin/env python3
"""tools/jit-rr-scan.py — JIT_RECORD 파일(.rr)을 읽어 «언제 무엇이 들어왔나» 를 gcount 로 보여 준다.

    tools/jit-rr-scan.py <file.rr> [--port 0x60] [--last 40]

용도 (DEBUG-INFRA §8.1): 입력째 기록한 판을 `JIT_REPLAY + JIT_BUDGET` 으로 이분할 때 **하한**
(= 마지막 사용자 입력의 gcount) 을 잡는다.  기본 포트 0x60 = i8042 데이터 — 스캔코드가 보인다.

★gcount 는 **근사값**이다.  B 레코드(포트 읽기 등)는 gcount 를 안 싣고 순서로만 소비되므로, 그 읽기
  «직전» 의 A 사건(IRQ·DMA) gcount 를 붙인다.  키 입력은 IRQ1 배달 직후 읽히므로 대개 수천 명령 안쪽이다.
★형식의 정본은 `src/guest/debug/jitrr.c` 의 `R_*` 열거와 `rec_len()` 이다 — 거기가 바뀌면 여기도.
"""
import argparse
import collections
import struct
import sys

R_IRQ, R_DMA, R_IN0, R_IN2, R_MMIO, R_TSC, R_MSR, R_BLOB, R_REP, R_END = \
    0x01, 0x02, 0x10, 0x12, 0x13, 0x14, 0x15, 0x16, 0x20, 0x7F
MAGIC = b'OSAIRR01'
HDR_LEN = 24


def varint(d, p):
    v = sh = 0
    while True:
        b = d[p]; p += 1
        v |= (b & 0x7F) << sh; sh += 7
        if not b & 0x80:
            return v, p


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    ap.add_argument('rr')
    ap.add_argument('--port', type=lambda s: int(s, 0), default=0x60, help='찍을 IN 포트 (기본 0x60)')
    ap.add_argument('--last', type=int, default=40, help='그 포트 읽기의 마지막 몇 개 (0 = 전부)')
    a = ap.parse_args()

    d = open(a.rr, 'rb').read()
    if d[:8] != MAGIC:
        sys.exit('%s: JIT_RECORD 파일이 아니다 (magic %r)' % (a.rr, d[:8]))
    ver = struct.unpack_from('<I', d, 8)[0]                     # 2 = R_IRQ 에 상태 해시 4 B (jitrr.c JRR_VERSION)
    committed = struct.unpack_from('<Q', d, 16)[0]            # 기록 판이 확정한 길이 — 그 뒤는 쓰다 만 꼬리
    n = committed if HDR_LEN <= committed <= len(d) else len(d)

    p, gc, nb = HDR_LEN, 0, 0
    irqs, vecs, hits = 0, collections.Counter(), []
    last_b_port = None                                         # R_REP 은 «직전 B 레코드» 의 반복이다
    ended = None
    while p < n:
        t = d[p]
        if t == R_IRQ:
            v, q = varint(d, p + 1); gc += v
            vecs[d[q]] += 1; irqs += 1; p = q + (9 if ver >= 2 else 5)
        elif t == R_DMA:
            v, q = varint(d, p + 1); gc += v
            q += 4; ln, q = varint(d, q); p = q + ln
        elif R_IN0 <= t <= R_IN2:
            sz = 1 << (t - R_IN0)
            port = struct.unpack_from('<H', d, p + 1)[0]
            val = int.from_bytes(d[p + 3:p + 3 + sz], 'little')
            nb += 1; last_b_port = port
            if port == a.port:
                hits.append((gc, val, 1))
            p += 3 + sz
        elif t == R_MMIO:
            nb += 1; last_b_port = None; p += 1 + 1 + 4 + d[p + 1]
        elif t in (R_TSC, R_MSR, R_BLOB):
            nb += 1; last_b_port = None; p += {R_TSC: 9, R_MSR: 13, R_BLOB: 10}[t]
        elif t == R_REP:
            rep, p = varint(d, p + 1); nb += rep
            if last_b_port == a.port and hits:
                g, val, k = hits[-1]; hits[-1] = (g, val, k + rep)
        elif t == R_END:
            ended, _ = varint(d, p + 1); break
        else:
            sys.exit('알 수 없는 태그 0x%02x @ %d — jitrr.c 의 형식이 바뀌었나' % (t, p))

    print('%s: %d B (확정 %d) · %s' % (a.rr, len(d), n,
          'END gcount=%d' % ended if ended is not None else '꼬리 잘림 (기록 판이 닫히기 전에 죽었다)'))
    print('IRQ %d · 마지막 A 사건 gcount=%d · 읽기값(B) %d' % (irqs, gc, nb))
    print('IRQ 벡터: ' + ' '.join('%02x×%d' % kv for kv in sorted(vecs.items())))
    print('port 0x%x 읽기 %d 건 (반복 접힘 포함 %d)' % (a.port, len(hits), sum(h[2] for h in hits)))
    for g, val, k in (hits[-a.last:] if a.last else hits):
        print('  gcount~%-12d val=%02x%s' % (g, val, '' if k == 1 else '  ×%d' % k))


if __name__ == '__main__':
    main()
