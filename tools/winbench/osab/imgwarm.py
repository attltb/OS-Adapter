#!/usr/bin/env python3
"""imgwarm.py <img>... — 이미지의 «데이터가 있는 구간만» 호스트 페이지 캐시로 읽고 (구멍은 건너뜀), 캐시에 든 양을 찍는다.
§cold-img (12-16): 빈 구간까지 cat 하면 8 GB 를 읽느라 14 GB 호스트에서 앞에 읽은 쪽이 다시 밀린다."""
import ctypes, mmap, os, sys
libc = ctypes.CDLL(None, use_errno=True)
def resident(fd, size):
    if not size: return 0
    libc.mmap.restype = ctypes.c_void_p
    libc.mmap.argtypes = [ctypes.c_void_p, ctypes.c_size_t, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_long]
    a = libc.mmap(None, size, mmap.PROT_READ, mmap.MAP_SHARED, fd, 0)
    n = (size + 4095) // 4096; vec = (ctypes.c_ubyte * n)()
    libc.mincore(ctypes.c_void_p(a), ctypes.c_size_t(size), vec)
    libc.munmap(ctypes.c_void_p(a), ctypes.c_size_t(size))
    return sum(1 for v in bytes(vec) if v & 1) * 4096
for p in sys.argv[1:]:
    fd = os.open(p, os.O_RDONLY); size = os.fstat(fd).st_size; off = 0; data = 0
    while off < size:
        try: off = os.lseek(fd, off, os.SEEK_DATA)
        except OSError: break
        end = os.lseek(fd, off, os.SEEK_HOLE)
        while off < end:
            n = len(os.pread(fd, min(8 << 20, end - off), off)); off += n; data += n
            if not n: break
    print(f"{os.path.basename(p)} data {data >> 20} MB · cached {resident(fd, size) >> 20} MB")
    os.close(fd)
