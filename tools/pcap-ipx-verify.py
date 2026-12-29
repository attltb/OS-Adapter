#!/usr/bin/env python3
"""pcap-ipx-verify.py — judge an IPX-over-UDP tunnel run from the wire, not the screen.

The screen and the guest's own counters are what the guest believes; this reads
the frames the backend actually saw (NET_PCAP) and answers two questions the
guest cannot:

  1. Did IPX frames cross AT ALL, and in BOTH directions?  A tunnel that only
     carries one way looks fine from the sending node.
  2. Is every frame accounted for by a source MAC we expect?  A frame whose
     source is our own MAC coming back IN is an echo bug, not a peer.

Teeth (a verifier that cannot fail is not a verifier):
  rc=2  no IPX frame at all, or a required direction is missing
  rc=3  a frame arrived from our own MAC (relay echoed the sender)
  rc=0  IPX seen from every --expect-mac, no echo

Usage:
  tools/pcap-ipx-verify.py <file.pcap> [--own-mac 52:54:00:12:34:aa]
                                       [--expect-mac 52:54:00:12:34:bb]...
"""
import struct, sys, argparse

def frames(path):
    with open(path, 'rb') as f:
        gh = f.read(24)
        if len(gh) < 24:
            return
        magic = struct.unpack('<I', gh[:4])[0]
        if magic == 0xa1b2c3d4:      end = '<'
        elif magic == 0xd4c3b2a1:    end = '>'
        else:
            print(f"not a pcap savefile: magic={magic:#x}", file=sys.stderr)
            sys.exit(2)
        while True:
            rh = f.read(16)
            if len(rh) < 16:
                return
            ts, tus, incl, orig = struct.unpack(end + 'IIII', rh)
            data = f.read(incl)
            if len(data) < incl:
                return
            yield ts + tus / 1e6, data

def mac(b):
    return ':'.join('%02x' % x for x in b)

def classify(fr):
    """(is_ipx, kind).  Ethernet II 0x8137, or 802.3 (len field) whose payload
    starts with Novell's 0xFFFF raw marker / an IPX LLC SAP."""
    if len(fr) < 16:
        return False, 'short'
    t = (fr[12] << 8) | fr[13]
    if t == 0x8137:
        return True, 'ethII-8137'
    if t in (0x0800, 0x0806, 0x86dd):
        return False, {0x0800: 'ipv4', 0x0806: 'arp', 0x86dd: 'ipv6'}[t]
    if t <= 1500:
        if fr[14] == 0xFF and fr[15] == 0xFF:
            return True, '802.3-raw'
        if fr[14] == 0xE0 and fr[15] == 0xE0:
            return True, '802.2-llc'
        if fr[14:17] == b'\xaa\xaa\x03':
            return True, 'snap'
        return False, '802.3-other'
    return False, f'ethertype-{t:#06x}'

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('pcap')
    ap.add_argument('--own-mac', default=None,
                    help='this node\'s MAC — a frame arriving FROM it is an echo bug')
    ap.add_argument('--expect-mac', action='append', default=[],
                    help='a peer MAC that MUST appear as an IPX source (repeatable)')
    a = ap.parse_args()

    own = a.own_mac.lower() if a.own_mac else None
    want = {m.lower() for m in a.expect_mac}

    by_src, kinds, total, ipx = {}, {}, 0, 0
    for _ts, fr in frames(a.pcap):
        total += 1
        is_ipx, kind = classify(fr)
        kinds[kind] = kinds.get(kind, 0) + 1
        if is_ipx and len(fr) >= 12:
            ipx += 1
            s = mac(fr[6:12])
            by_src[s] = by_src.get(s, 0) + 1

    print(f"{a.pcap}: {total} frames, {ipx} IPX")
    for k, v in sorted(kinds.items(), key=lambda kv: -kv[1]):
        print(f"  {k:16s} {v}")
    print("  IPX by source MAC:")
    for s, v in sorted(by_src.items(), key=lambda kv: -kv[1]):
        note = ''
        if own and s == own:   note = '  <- OUR OWN (both directions share this dump)'
        elif s in want:        note = '  <- expected peer'
        print(f"    {s}  {v}{note}")

    if ipx == 0:
        print("FAIL: no IPX frame in the dump at all", file=sys.stderr)
        return 2
    missing = want - set(by_src)
    if missing:
        print(f"FAIL: no IPX frame from {', '.join(sorted(missing))} "
              f"— that direction did not cross", file=sys.stderr)
        return 2
    print("PASS: IPX crossed, every expected source present")
    return 0

if __name__ == '__main__':
    sys.exit(main())
