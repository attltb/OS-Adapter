# tools/winbench/osab/crashwatch.py <outdir> — osab ours 판 곁에서 Win9x 오류 창을 잡아 «자세히» · 스택 덤프 캡처 (12-12 그림판 HV 오류 조사).  CW_STACK=1 = 스택 덤프 · CW_STOP=1 = 잡으면 판 끝냄 · CW_SWITCH=jit (CW_SWITCH_AT=n) = n 번째 오류 뒤 라이브 엔진 전환.
# crashwatch.py <outdir> — prun 판이 사는 동안 3 초마다 화면을 찍어, Win9x 오류 아이콘 (빨간 원 + 흰 X) 이 보이면 Alt+D (자세히) 를 누르고 저장.
import subprocess, sys, time, os
from PIL import Image
out = sys.argv[1]; os.makedirs(out, exist_ok=True)
def alive():
    r = subprocess.run(['tools/prun.sh', 'status'], capture_output=True, text=True)
    return 'ALIVE' in r.stdout
def icon(im):
    im = im.convert('RGB'); W, H = im.size; px = im.load()
    for y in range(0, H - 32, 4):
        for x in range(0, W - 32, 4):
            r, g, b = px[x, y]
            if r > 200 and g < 50 and b < 50:
                red = sum(1 for dy in range(0, 32, 2) for dx in range(0, 32, 2)
                          if (lambda p: p[0] > 200 and p[1] < 50 and p[2] < 50)(px[x + dx, y + dy]))
                white = sum(1 for dy in range(8, 24, 2) for dx in range(8, 24, 2)
                            if (lambda p: p[0] > 230 and p[1] > 230 and p[2] > 230)(px[x + dx, y + dy]))
                if red > 60 and white > 6: return (x, y)
    return None
n = 0; t0 = time.time(); seen = 0; swt = 0; sw = os.environ.get('CW_SWITCH')
while time.time() - t0 < 300 and not alive(): time.sleep(1)
while alive():
    f = f'{out}/w.png'
    subprocess.run(['tools/prun.sh', 'shot', f], capture_output=True)
    try: hit = icon(Image.open(f))
    except Exception: hit = None
    if hit and time.time() - seen > 20:
        n += 1; seen = time.time()
        if os.environ.get('CW_TOUCH'): open(os.environ['CW_TOUCH'], 'w').write(f'{n}\n')   # CW_TOUCH=<file> — 잡은 즉시 파일을 만든다 (root ftrace 가 보고 멈춤)
        os.replace(f, f'{out}/crash{n}-a.png')
        if os.environ.get('CW_RAMDUMP') == '1':   # 오류 창이 뜬 채 게스트 RAM 통째 (포렌식 — 스택 아래 죽은 영역 · 코드)
            subprocess.run(['tools/prun.sh', 'ramdump', os.path.abspath(f'{out}/crash{n}.ram')], capture_output=True); time.sleep(4)
        subprocess.run(['tools/prun.sh', 'alt', 'd'], capture_output=True); time.sleep(2)
        subprocess.run(['tools/prun.sh', 'shot', f'{out}/crash{n}-b.png'], capture_output=True)
        if os.environ.get('CW_STACK') == '1':
            P = lambda *a: (subprocess.run(['tools/prun.sh', *a], capture_output=True), time.sleep(1))
            P('key', 'tab'); P('key', 'pgdn'); subprocess.run(['tools/prun.sh', 'shot', f'{out}/crash{n}-c.png'], capture_output=True)
            P('key', 'pgdn'); subprocess.run(['tools/prun.sh', 'shot', f'{out}/crash{n}-d.png'], capture_output=True)
            P('alt', 'c'); time.sleep(1)
        print(f'crash {n} at {time.time()-t0:.0f}s icon {hit}', flush=True)
        if os.environ.get('CW_STOP') == '1': subprocess.run(['tools/prun.sh', 'stop'], capture_output=True); break
        if os.environ.get('CW_SNAP') and n == int(os.environ.get('CW_SNAP_AT', '2')):
            # CW_SNAP=<RUND> — n 번째 오류 뒤 게스트를 세우고 (콘솔) SNAPDBG + 그 순간의 C: · S: 사본을 <out>/snap/ 에 얼린 뒤 판을 끝낸다
            #   (나쁜 상태의 부팅을 JIT_RECORD 시작점으로 — 12-12)
            import shutil, glob
            stage = open('/tmp/osa-run/default/stage').read().strip(); sb = f'{stage}/SNAPSHOT/SNAPDBG.BIN'
            m0 = os.path.getmtime(sb) if os.path.exists(sb) else 0
            subprocess.run(['tools/prun.sh', 'open'], capture_output=True); time.sleep(2)
            subprocess.run(['tools/prun.sh', 'cmd', 'snap'], capture_output=True)
            for _ in range(120):
                if os.path.exists(sb) and os.path.getmtime(sb) > m0: break
                time.sleep(1)
            time.sleep(3); sd = f'{out}/snap'; os.makedirs(sd, exist_ok=True)
            shutil.copy(sb, f'{sd}/SNAPDBG.BIN')
            rund = os.environ['CW_SNAP']
            for d in ('C.IMG', 'S.IMG'): subprocess.run(['cp', '--sparse=always', f'{rund}/disks/{d}', f'{sd}/{d}'])
            for f in glob.glob(f'{rund}/*.BIN'): shutil.copy(f, sd)
            print(f'snap saved {sd} at {time.time()-t0:.0f}s (m0={m0})', flush=True)
            subprocess.run(['tools/prun.sh', 'stop'], capture_output=True); break
        # CW_SWITCH=jit · CW_SWITCH_AT=n — n 번째 오류 뒤 같은 판을 라이브로 다른 엔진에 (게스트 상태 탓인지 엔진 탓인지 가름)
        if sw and n == int(os.environ.get('CW_SWITCH_AT', '2')):
            for a in (['open'], ['cmd', f'engine {sw}'], ['cont']):
                subprocess.run(['tools/prun.sh', *a], capture_output=True); time.sleep(2)
            print(f'switch -> {sw} at {time.time()-t0:.0f}s', flush=True)
            swt = time.time()
    if sw and n >= int(os.environ.get('CW_SWITCH_AT', '2')) and swt and os.environ.get('CW_SWITCH_BACK_S') and time.time() - swt > int(os.environ['CW_SWITCH_BACK_S']):
        for a in (['open'], ['cmd', 'engine hv'], ['cont']):   # CW_SWITCH_BACK_S=s — 그만큼 뒤 HV 로 되돌림 (전환이 상태를 지웠나 가름)
            subprocess.run(['tools/prun.sh', *a], capture_output=True); time.sleep(2)
        print(f'switch -> hv at {time.time()-t0:.0f}s', flush=True); swt = 0
    time.sleep(3)
print('watch end crashes', n)
