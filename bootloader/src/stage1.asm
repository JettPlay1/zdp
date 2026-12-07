; =============================================================================
; stage1.asm - MBR code
;
; BIOS loads this sector to 0000:7C00. We:
;   1. relocate the whole sector (code + partition table) to 0000:0600,
;   2. set SS:SP = 0000:7C00 and remember DL (boot drive),
;   3. read LBA 2 - 33 (32 sectors, stage2) to 0000:8000
;   4. jmp 0000:8000 with DL = boot drive.
; =============================================================================
        bits 16
        org 0x0600

STAGE2_LBA      equ 2
STAGE2_SECTORS  equ 32
STAGE2_ADDR     equ 0x8000

start:
        cli
        xor ax, ax
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov sp, 0x7C00
        sti
        cld
        ; relocate 512 bytes 0000:7C00 -> 0000:0600 (keeps partition table)
        mov si, 0x7C00
        mov di, 0x0600
        mov cx, 256
        rep movsw
        jmp 0x0000:relocated

relocated:
        mov [boot_drive], dl

        ; --- check INT 13h extensions ---
        mov ah, 0x41
        mov bx, 0x55AA
        int 0x13
        jc .no_ext
        cmp bx, 0xAA55
        jne .no_ext
        test cl, 1                      ; bit 0: packet (42h/43h) access
        jz .no_ext

        ; --- read stage2, up to 3 attempts ---
        mov di, 3
.retry:
        mov si, dap
        mov dl, [boot_drive]
        mov ah, 0x42
        int 0x13
        jnc .loaded
        xor ah, ah                      ; reset disk system
        mov dl, [boot_drive]
        int 0x13
        dec di
        jnz .retry
        mov si, msg_read
        jmp fatal

.loaded:
        mov dl, [boot_drive]
        jmp 0x0000:STAGE2_ADDR

.no_ext:
        mov si, msg_noext
        ; fall through

; print NUL-terminated string at DS:SI, then halt forever
fatal:
        lodsb
        test al, al
        jz .halt
        mov ah, 0x0E
        mov bx, 0x0007
        int 0x10
        jmp fatal
.halt:
        sti
        hlt
        jmp .halt

; ---------------------------------------------------------------------------
dap:
        db 0x10, 0                      ; size, reserved
        dw STAGE2_SECTORS               ; sector count
        dw STAGE2_ADDR, 0x0000          ; offset, segment
        dq STAGE2_LBA                   ; LBA

msg_noext:  db "ZPD: BIOS has no INT 13h extensions. Halted.", 13, 10, 0
msg_read:   db "ZPD: cannot read stage2 (disk error). Halted.", 13, 10, 0

boot_drive: db 0x80

        times 446-($-$$) db 0           ; errors out if code exceeds 446 bytes
