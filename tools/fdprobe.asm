; tools/fdprobe.asm — INT 13h floppy status probe (DOS .COM)
;
; Prints the raw INT 13h return for a read off drive A:, twice in a row (the
; first call after a media change legitimately reports 06h, so a single sample
; is ambiguous).  Used to compare the FDC → BIOS → DOS error class of an EMPTY
; drive across oracle axes: 86Box (period Award BIOS) vs our SeaBIOS.
;
;   nasm -f bin tools/fdprobe.asm -o build/FDPROBE.COM
;
; Output:  "1 AH=xx CF=y  2 AH=xx CF=y"
        org 0x100

        mov     dl, 0
        mov     ah, 0
        int     0x13            ; reset disk system first

        mov     bl, '1'
        call    probe
        mov     bl, '2'
        call    probe

        mov     ah, 0x4C
        int     0x21

; ---- one INT 13h AH=02 read of C0 H0 S1 into ds:bx=buf ----
probe:
        push    bx
        mov     al, bl
        call    putc
        mov     al, ' '
        call    putc

        mov     ax, 0x0201      ; read 1 sector
        mov     cx, 0x0001      ; cyl 0, sector 1
        mov     dx, 0x0000      ; head 0, drive 0 (A:)
        mov     bx, buf
        int     0x13
        pushf
        mov     dl, ah          ; status

        mov     al, 'A'
        call    putc
        mov     al, 'H'
        call    putc
        mov     al, '='
        call    putc
        mov     al, dl
        call    puthex

        mov     al, ' '
        call    putc
        mov     al, 'C'
        call    putc
        mov     al, 'F'
        call    putc
        mov     al, '='
        call    putc
        popf
        mov     al, '0'
        jnc     .nc
        mov     al, '1'
.nc:    call    putc
        mov     al, ' '
        call    putc
        mov     al, ' '
        call    putc
        pop     bx
        ret

puthex:                         ; AL = byte
        push    ax
        shr     al, 4
        call    .nib
        pop     ax
        and     al, 0x0F
.nib:   add     al, '0'
        cmp     al, '9'
        jbe     putc
        add     al, 7
putc:                           ; AL = char
        push    ax
        push    dx
        mov     dl, al
        mov     ah, 0x02
        int     0x21
        pop     dx
        pop     ax
        ret

buf:    times 512 db 0
