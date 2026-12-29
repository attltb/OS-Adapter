; tools/mbr-bootstrap.asm — standard generic MBR bootstrap (boot code only).
;
; A real disk that has been through FDISK always carries this bootstrap in the
; MBR's first 446 bytes; our synthesized "blank" install-target disk was missing
; it (only the partition table + 0x55AA were written), producing a state no real
; disk-prep tool creates.  MS-DOS SETUP then edits the pre-existing partition
; (type/active) without ever writing a bootstrap, so C: won't boot.  This blob
; fills that gap so the synthesized disk matches a real FDISK'd disk.
;
; Behaviour = the classic MS-DOS/generic MBR:
;   relocate self 0000:7C00 -> 0000:0600, scan the partition table for the
;   active (0x80) entry, CHS-read its VBR to 0000:7C00, verify 0xAA55, and
;   chain to it with DL=BIOS drive and DS:SI -> the active partition entry.
;   On no-active / bad-table / read-error: print a message and INT 18h
;   (hand back to BIOS: next boot device / ROM BASIC), then hlt-spin.
;
; Assembled to exactly 446 bytes (0x1BE) — the boot-code area only.  The
; partition table (offset 0x1BE) and 0xAA55 signature are written separately by
; tools/make-guest-image.sh, so this blob never carries a partition table itself.
;
; Rebuild:  nasm -f bin tools/mbr-bootstrap.asm -o tools/mbr-bootstrap.bin

BITS 16
ORG 0x0600                      ; we relocate here before doing anything absolute

RELOC   equ 0x0600
LOAD    equ 0x7C00
PTABLE  equ RELOC + 0x1BE       ; partition table inside the relocated copy

_entry:
    cli
    xor     ax, ax
    mov     ds, ax
    mov     es, ax
    mov     ss, ax
    mov     sp, LOAD            ; stack grows down from 0x7C00
    ; relocate the 512-byte MBR from 0000:7C00 to 0000:0600 so we can load the
    ; VBR to 0x7C00 without overwriting ourselves.
    mov     si, LOAD
    mov     di, RELOC
    mov     cx, 256
    cld
    rep movsw
    jmp     0x0000:_reloc       ; far jump into the relocated copy (fixes CS:IP)

_reloc:
    sti
    mov     [drive], dl         ; preserve BIOS boot drive number

    ; ── find the active (0x80) partition entry ───────────────────────────
    mov     si, PTABLE
    mov     cx, 4
.scan:
    mov     al, [si]
    cmp     al, 0x80
    je      .load
    test    al, al              ; boot flag must be 0x00 or 0x80
    jnz     .bad_table
    add     si, 16
    loop    .scan
    mov     si, msg_noos        ; no active partition
    jmp     .fail
.bad_table:
    mov     si, msg_badtab
    jmp     .fail

    ; ── CHS-read the active partition's VBR to 0000:7C00 ─────────────────
.load:
    mov     [part], si          ; remember the entry for the chain hand-off
    mov     dh, [si+1]          ; start head
    mov     cx, [si+2]          ; CL = sector | cyl-hi, CH = cyl-lo
    mov     dl, [drive]
    mov     bx, LOAD
    mov     ax, 0x0201          ; AH=02 read, AL=01 sector
    int     0x13
    jc      .read_err
    cmp     word [LOAD + 0x1FE], 0xAA55
    jne     .noboot

    ; ── chain to the VBR (DL=drive, DS:SI -> active partition entry) ─────
    mov     dl, [drive]
    mov     si, [part]
    jmp     0x0000:LOAD

.read_err:
    mov     si, msg_readerr
    jmp     .fail
.noboot:
    mov     si, msg_noos
.fail:
    call    print
    int     0x18                ; BIOS: try next device / ROM BASIC
.hang:
    hlt
    jmp     .hang

; print NUL-terminated string at DS:SI via BIOS teletype.
print:
    lodsb
    test    al, al
    jz      .ret
    mov     ah, 0x0E
    mov     bx, 0x0007
    int     0x10
    jmp     print
.ret:
    ret

drive:  db 0
part:   dw 0
msg_badtab:  db "Invalid partition table", 0
msg_readerr: db "Error loading operating system", 0
msg_noos:    db "Missing operating system", 0

times 446-($-$$) db 0           ; pad to the 446-byte boot-code area
