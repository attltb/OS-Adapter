# osab_watch.py <scenario disk img> <outdir> <limit s> — Windows box-check (tools/win-box-check.sh): polls \OSAB\OUT.TXT on the
# scenario disk (FAT32 · osab_disk.py) while the guest runs, notes the host time each «marker» line lands, ends at marker 00ffff.
# Writes <outdir>/OUT.TXT and <outdir>/clock.txt (ratio(host/guest) between markers ff00ff and 00ffff — osab_parse.py reads it).
import sys,time,re,os,subprocess
sys.argv,a=[sys.argv[0],'x'],sys.argv[1:]
import importlib.util,struct
P=63*512; N=64*2048-63; FS=1008
def read(img):
    with open(img,'rb') as f: f.seek(P); b=f.read(2<<20)
    rsv=struct.unpack_from('<H',b,14)[0]; fs=struct.unpack_from('<I',b,36)[0]; D=(rsv+2*fs)*512
    d=b[D+512:D+1024]
    for i in range(0,512,32):
        e=d[i:i+32]
        if e[:11]==b'OUT     TXT':
            c=struct.unpack_from('<H',e,20)[0]<<16|struct.unpack_from('<H',e,26)[0]; n=struct.unpack_from('<I',e,28)[0]; r=b''
            while 2<=c<0x0FFFFFF0 and len(r)<n: r+=b[D+(c-2)*512:D+(c-1)*512]; c=struct.unpack_from('<I',b,rsv*512+c*4)[0]&0x0FFFFFFF
            return r[:n].decode('cp949','replace')
    return ''
t0=time.time(); seen={}; s=''
while time.time()-t0<float(a[2]):
    try: s=read(a[0])
    except Exception as ex: s=''
    for k,v in re.findall(r'marker (\w+) shown=([\d.]+)',s):
        if k not in seen: seen[k]=(time.time(),float(v)/1000)
    if '00ffff' in seen: break
    time.sleep(0.5)
open(os.path.join(a[1],'OUT.TXT'),'w',encoding='utf-8').write(s)
w=sorted(float(x) for x in re.findall(r' notepad win=([\d.]+)',s)); ws=[float(x) for x in re.findall(r' notepad win=([\d.]+)',s)]
if w:
    import statistics as st
    print('n=%d first=%.1f median=%.1f min=%.1f max=%.1f'%(len(w),ws[0],st.median(w),w[0],w[-1]))
if len(seen)==2:
    g=seen['00ffff'][1]-seen['ff00ff'][1]; h=seen['00ffff'][0]-seen['ff00ff'][0]; print('clock guest=%.2f host=%.2f ratio=%.3f'%(g,h,h/g))
    open(os.path.join(a[1],'clock.txt'),'w').write('ratio(host/guest)=%.4f  (osab_watch: host / guest between markers ff00ff and 00ffff)\n'%(h/g))
else: print('NO END after %.0f s'%(time.time()-t0), seen)
