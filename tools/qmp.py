#!/usr/bin/env python3
# qmp.py — minimal QMP client for qrun (appliance) control/observation.
# Connects, does the capabilities handshake, runs each command, prints returns.
# Commands are '--'-separated groups of: <command> [json-arguments].
#
#   qmp.py <sock> query-status
#   qmp.py <sock> screendump '{"filename":"/abs.png","format":"png"}'
#   qmp.py <sock> send-key '{"keys":[{"type":"qcode","data":"ret"}]}'
#   qmp.py <sock> query-status -- quit
import socket, json, sys

def main():
    sock_path = sys.argv[1]
    groups, cur = [], []
    for a in sys.argv[2:]:
        if a == '--':
            if cur: groups.append(cur); cur = []
        else:
            cur.append(a)
    if cur: groups.append(cur)

    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(sock_path)
    f = s.makefile('rw')
    f.readline()                                            # QMP greeting
    f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n"); f.flush()
    f.readline()                                            # capabilities return

    def run(cmd, args):
        msg = {"execute": cmd}
        if args:
            msg["arguments"] = json.loads(args)
        f.write(json.dumps(msg) + "\n"); f.flush()
        while True:                                         # skip async events
            line = f.readline()
            if not line:
                return None
            obj = json.loads(line)
            if "return" in obj or "error" in obj:
                return obj

    rc = 0
    for g in groups:
        r = run(g[0], g[1] if len(g) > 1 else None)
        print(f"{g[0]}: {json.dumps(r)}")
        if r is None or "error" in (r or {}):
            rc = 1
    s.close()
    sys.exit(rc)

main()
