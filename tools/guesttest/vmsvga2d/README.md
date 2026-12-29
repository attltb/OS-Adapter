# VMware SVGA II 2D 시험 (§X3 · docs/device/DESIGN-PARAVIRT-DEVICES.md X3)

Linux 게스트 (Debian 12 · `experiments/ini/p4/x3-vmsvga-debian.ini`) 안에서 `vmwgfx` 를 떼고 sysfs `resource0/1/2` 로
장치를 직접 몬다 — 드라이버가 안 쓰는 RECT_FILL · RECT_COPY (겹침 둘) · DEFINE_CURSOR · DEFINE_ALPHA_CURSOR 를 시험한다.
판정은 VRAM 되읽기 (`/root/x3.txt`) · 커서는 화면 스냅샷으로 (단계마다 12 초씩 멈춘다: fill · copy · cursor-mono · moved · alpha · off).

넣는 법 (게스트를 `poweroff` 한 뒤 — 판의 디스크 사본에):

    M=build/run-headless/p4/x3-vmsvga-debian
    debugfs -w -R "write tools/guesttest/vmsvga2d/x3t.py /root/x3t.py" "$M/disks/C.IMG?offset=1048576"
    debugfs -w -R "write tools/guesttest/vmsvga2d/x3t.sh /root/x3t.sh" "$M/disks/C.IMG?offset=1048576"
    OSA_KEEP=1 tools/prun.sh start experiments/ini/p4/x3-vmsvga-debian.ini CPU=HV_ONLY
    # root/osa 로그인 → sh x3t.sh  (끝나면 vmwgfx 를 다시 붙이고 결과를 찍는다)
