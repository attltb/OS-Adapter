; pit61 — 카운터 2 로 짧은 루프를 재고 61h 에 쓴 뒤 읽는 부트 섹터 (WinBench 96 의 CPU 속도 재기와 같은 순서 · UPSTREAM-DEFECTS §2.8)
;   nasm -f bin pit61.asm -o pit61.img
;   qemu-system-i386 -accel kvm -machine pc[,kernel_irqchip=split] -m 16 -display none -net none -debugcon stdio \
;     -device isa-debug-exit,iobase=0xf4 -drive file=pit61.img,format=raw
;   한 줄 = 16 진 틱 넷: 61h 로 GATE 를 내린 뒤 읽기 (긴 · 짧은 루프) | GATE 를 둔 채 읽기 (긴 · 짧은).  결함 = 앞의 둘이 같다.
org 0x7c00
 xor ax,ax
 mov ds,ax
 mov ss,ax
 mov sp,0x7c00
 cli
 mov bp,4
again:
 mov cx,200*62      ; 긴 루프
 mov bl,0           ; WB96 순서: 끝에 GATE 를 내리고 읽음
 call meas
 mov cx,400
 call meas
 mov cx,200*62
 mov bl,1           ; GATE 를 둔 채 읽음
 call meas
 mov cx,400
 call meas
 mov al,10
 out 0xe9,al
 dec bp
 jnz again
 mov al,0
 out 0xf4,al
 hlt
meas:
 push cx
 in al,0x61
 and al,0xfc
 out 0x61,al
 mov al,0xb4
 out 0x43,al
 xor al,al
 out 0x42,al
 out 0x42,al
 xor dx,dx
 in al,0x61
 mov si,ax
 or al,1
 out 0x61,al
 mov ax,0x7aaa
 mov di,ax
 mov [0x600],cx
 mov cx,0x5555
 push bp
 mov bp,[0x600]
.l: div cx
 mov ax,di
 dec bp
 jnz .l
 pop bp
 test bl,bl
 jnz .r
 mov ax,si
 out 0x61,al
.r: in al,0x42
 mov ah,al
 in al,0x42
 xchg al,ah
 neg ax
 mov cx,4
.h: rol ax,4
 push ax
 and al,15
 add al,'0'
 cmp al,'9'
 jbe .d
 add al,39
.d: out 0xe9,al
 pop ax
 loop .h
 mov al,' '
 out 0xe9,al
 pop cx
 ret
times 510-($-$$) db 0
dw 0xaa55
