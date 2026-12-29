#!/usr/bin/env python3
"""tools/ivshmem-test.py — §v4 IVSHMEM doorbell test kit (docs/device/DESIGN-PARAVIRT-DEVICES.md §7 V4).

  ivshmem-test.py server [-S /tmp/ivshmem_socket] [-m MB] [-n vectors]
      An ivshmem server speaking QEMU's protocol (docs/specs/ivshmem-spec.rst · contrib/ivshmem-server): hands each
      client an ID (lowest free, from 0), the shared memory (a memfd) and eventfds — N per client.  Foreground.
  ivshmem-test.py peer [-S sock] [-n vectors] [--ring ID:VEC]... [--wait SECONDS] [--write OFF:TEXT] [--read OFF:LEN]
      A client: prints its ID, writes/reads the shared memory, rings peers (Doorbell), and waits for its own
      vectors to be rung (prints `RUNG vector V`).

QEMU's own server/client (contrib/) need QEMU's build; this is the same protocol in Python for our runs.
"""
import argparse, os, select, socket, struct, sys, time, mmap


def send(sock, num, fd=None):
    data = struct.pack('<q', num)
    if fd is None:
        sock.sendall(data)
    else:
        socket.send_fds(sock, [data], [fd])


def server(a):
    if os.path.exists(a.socket):
        os.unlink(a.socket)
    size = a.size << 20
    shm = os.memfd_create('ivshmem')
    os.ftruncate(shm, size)
    ls = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    ls.bind(a.socket)
    ls.listen(8)
    peers = {}                      # id -> (sock, [eventfds])
    print(f'[server] {a.socket} · {a.size} MB · {a.vectors} vector(s)', flush=True)
    while True:
        rd = [ls] + [p[0] for p in peers.values()]
        r, _, _ = select.select(rd, [], [])
        for s in r:
            if s is ls:
                c, _ = ls.accept()
                pid = next(i for i in range(65536) if i not in peers)
                fds = [os.eventfd(0) for _ in range(a.vectors)]
                send(c, 0)                          # version
                send(c, pid)                        # its ID
                send(c, -1, shm)                    # shared memory
                for oid, (osk, ofds) in peers.items():   # the others → it
                    for fd in ofds:
                        send(c, oid, fd)
                for oid, (osk, ofds) in peers.items():   # it → the others
                    for fd in fds:
                        try:
                            send(osk, pid, fd)
                        except OSError:
                            pass
                for fd in fds:                      # its own (interrupt setup)
                    send(c, pid, fd)
                peers[pid] = (c, fds)
                print(f'[server] peer {pid} connected', flush=True)
            else:
                pid = next(i for i, p in peers.items() if p[0] is s)
                try:
                    gone = not s.recv(1)
                except OSError:
                    gone = True
                if gone:
                    s.close()
                    for fd in peers[pid][1]:
                        os.close(fd)
                    del peers[pid]
                    for osk, _ in peers.values():
                        try:
                            send(osk, pid)
                        except OSError:
                            pass
                    print(f'[server] peer {pid} left', flush=True)


def recv(sock):
    msg, fds, _, _ = socket.recv_fds(sock, 8, 1)
    if len(msg) < 8:
        msg += sock.recv(8 - len(msg), socket.MSG_WAITALL)
    if len(msg) < 8:
        raise SystemExit('[peer] server closed')
    return struct.unpack('<q', msg)[0], (fds[0] if fds else None)


def peer(a):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.connect(a.socket)
    ver, _ = recv(s)
    assert ver == 0, ver
    me, _ = recv(s)
    peers = {}
    mem = None
    while mem is None:
        n, fd = recv(s)
        if n == -1:
            mem = mmap.mmap(fd, os.fstat(fd).st_size)
        elif fd is not None:
            peers.setdefault(n, []).append(fd)
    print(f'[peer] ID {me} · {len(mem) >> 20} MB', flush=True)

    def pump(timeout):
        r, _, _ = select.select([s], [], [], timeout)
        while r:
            n, fd = recv(s)
            if fd is not None:
                peers.setdefault(n, []).append(fd)
            else:
                peers.pop(n, None)
                print(f'[peer] peer {n} left', flush=True)
            r, _, _ = select.select([s], [], [], 0)

    pump(0.5)                                       # our own eventfds + the others
    for w in a.write:
        off, text = w.split(':', 1)
        mem[int(off, 0):int(off, 0) + len(text)] = text.encode()
    for r in a.read:
        off, ln = (int(x, 0) for x in r.split(':'))
        print(f'[peer] mem[{off:#x}] = {bytes(mem[off:off + ln])!r}', flush=True)
    print(f'[peer] peers: {sorted(k for k in peers if k != me)}', flush=True)
    for r in a.ring:
        pid, vec = (int(x) for x in r.split(':'))
        if pid in peers and vec < len(peers[pid]):
            os.eventfd_write(peers[pid][vec], 1)
            print(f'[peer] rang {pid}:{vec}', flush=True)
        else:
            print(f'[peer] ★peer {pid} vector {vec} not connected', flush=True)
    end = time.time() + a.wait
    while time.time() < end:
        own = peers.get(me, [])
        r, _, _ = select.select([s] + own, [], [], max(0, end - time.time()))
        for fd in r:
            if fd is s:
                pump(0)
            else:
                os.eventfd_read(fd)
                print(f'[peer] RUNG vector {own.index(fd)}', flush=True)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sp = p.add_subparsers(dest='cmd', required=True)
    for name in ('server', 'peer'):
        q = sp.add_parser(name)
        q.add_argument('-S', '--socket', default='/tmp/ivshmem_socket')
        q.add_argument('-n', '--vectors', type=int, default=1)
        if name == 'server':
            q.add_argument('-m', '--size', type=int, default=4, help='MB (QEMU contrib default 4)')
        else:
            q.add_argument('--ring', action='append', default=[], metavar='ID:VEC')
            q.add_argument('--wait', type=float, default=0)
            q.add_argument('--write', action='append', default=[], metavar='OFF:TEXT')
            q.add_argument('--read', action='append', default=[], metavar='OFF:LEN')
    a = p.parse_args()
    (server if a.cmd == 'server' else peer)(a)


if __name__ == '__main__':
    main()
