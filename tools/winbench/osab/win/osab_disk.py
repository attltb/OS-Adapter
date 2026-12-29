r"""osab_disk.py mk <img> <scen.txt utf8> [extra file …] | get <img> <outdir> — 64 MB FAT32 (mkdisk.sh 와 같은 꼴) with \OSAB\SCEN.TXT · read \OSAB\* back (<outdir> must exist).
Windows box-check (tools/win-box-check.sh) — no mtools there."""
import sys, struct, os
SEC=512; P=63; TOT=64*2048; N=TOT-P; RSV=32; SPC=1
fs=1
while True:
    cl=(N-RSV-2*fs)//SPC
    need=((cl+2)*4+SEC-1)//SEC
    if need<=fs: break
    fs=need
def ent(name, attr, c, size): return name+bytes([attr])+b'\0'*8+struct.pack('<H',c>>16)+b'\0\0'+struct.pack('<HHI',0x5D8F,c&0xffff,size)[0:0]+struct.pack('<H',0x0000)+struct.pack('<H',0x5D8F)[0:0]
def dent(name, attr, c, size):
    d=bytearray(32); d[0:11]=name; d[11]=attr; d[20:22]=struct.pack('<H',c>>16)
    d[24:26]=struct.pack('<H',0x5D8F); d[16:18]=struct.pack('<H',0x5D8F); d[26:28]=struct.pack('<H',c&0xffff); d[28:32]=struct.pack('<I',size); return bytes(d)
def n83(path):
    b, _, e = os.path.basename(path).upper().rpartition('.')
    if not b: b, e = e, ''
    return (b[:8].ljust(8) + e[:3].ljust(3)).encode('latin1')
def mk(img, scen, *extra):
    t=open(scen,encoding='utf-8').read().replace('\r','').replace('\n','\r\n').encode('cp949')
    files=[(b'SCEN    TXT', t)] + [(n83(x), open(x,'rb').read()) for x in extra]   # box-check.sh: scen/<시나리오>-extra/* too
    assert len(files) <= 14, 'one directory cluster (16 entries)'
    b=bytearray(TOT*SEC)
    b[440:444]=struct.pack('<I',0x05AB0001)
    def chs(l): return bytes([(l//63)%16, (l%63+1)|(((l//1008)>>2)&0xC0), (l//1008)&0xFF])
    b[446:462]=b'\x80'+chs(P)+b'\x0c'+chs(TOT-1)+struct.pack('<II',P,N); b[510:512]=b'\x55\xaa'
    bs=bytearray(512); bs[0:3]=b'\xeb\x58\x90'; bs[3:11]=b'MSWIN4.1'
    struct.pack_into('<HBHBHHBHHHII',bs,11,SEC,SPC,RSV,2,0,0,0xF8,0,63,16,P,N)
    struct.pack_into('<IHHIHH',bs,36,fs,0,0,2,1,6)
    bs[64]=0x80; bs[66]=0x29; bs[67:71]=struct.pack('<I',0x05AB0001); bs[71:82]=b'OSAB       '; bs[82:90]=b'FAT32   '; bs[510:512]=b'\x55\xaa'
    o=P*SEC; b[o:o+512]=bs; b[o+6*SEC:o+7*SEC]=bs
    fat=[0x0FFFFFF8,0x0FFFFFFF,0x0FFFFFFF,0x0FFFFFFF]       # 0 · 1 · root (2) · \OSAB (3)
    D=o+(RSV+2*fs)*SEC; C=lambda c:D+(c-2)*SPC*SEC
    ents=dent(b'.          ',0x10,3,0)+dent(b'..         ',0x10,0,0)
    for name, data in files:
        first=len(fat); nc=max(1,(len(data)+SEC*SPC-1)//(SEC*SPC))
        fat+=[first+1+i for i in range(nc-1)]+[0x0FFFFFFF]
        b[C(first):C(first)+len(data)]=data
        ents+=dent(name,0x20,first,len(data))
    fi=bytearray(512); fi[0:4]=b'RRaA'; fi[484:488]=b'rrAa'; struct.pack_into('<II',fi,488,cl-(len(fat)-2),len(fat)); fi[510:512]=b'\x55\xaa'
    b[o+SEC:o+2*SEC]=fi; b[o+7*SEC:o+8*SEC]=fi
    f=struct.pack('<%dI'%len(fat),*fat)
    for k in (0,1): p=o+(RSV+k*fs)*SEC; b[p:p+len(f)]=f
    r=dent(b'OSAB       ',8,0,0)+dent(b'OSAB       ',0x10,3,0); b[C(2):C(2)+len(r)]=r
    b[C(3):C(3)+len(ents)]=ents
    open(img,'wb').write(b); print('clusters',cl,'files',' '.join('%s %d'%(n.decode().strip(),len(d)) for n,d in files))
def get(img, out):
    b=open(img,'rb').read(); o=P*SEC; D=o+(RSV+2*fs)*SEC
    def chain(c):
        r=b''
        while 2<=c<0x0FFFFFF0: r+=b[D+(c-2)*SEC:D+(c-1)*SEC]; c=struct.unpack_from('<I',b,o+RSV*SEC+c*4)[0]&0x0FFFFFFF
        return r
    d=chain(3)
    for i in range(0,len(d),32):
        e=d[i:i+32]
        if e[0] in (0,0xE5) or e[11]&0x18 or e[11]==0xF: continue
        c=struct.unpack_from('<H',e,20)[0]<<16|struct.unpack_from('<H',e,26)[0]; sz=struct.unpack_from('<I',e,28)[0]
        n=e[0:8].decode('latin1').strip()+'.'+e[8:11].decode('latin1').strip(); open(os.path.join(out,n),'wb').write(chain(c)[:sz]); print(n,sz)
{'mk':mk,'get':get}[sys.argv[1]](*sys.argv[2:])
