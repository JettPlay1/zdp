; =============================================================================
; stage2.asm - second stage.
;
; Loaded by stage1. Entry: CS=0, DL = boot drive.
; Steps:
;   1. read config (LBA 1), fall back to defaults unless magic "ZPDB",
;      version 1 and 0x55AA at offset 510 are all present
;   2. call game_run
;   3. back to text mode 03h
;   4. password prompt (SHA-256(salt || password)), if a password is set
;      then wipe every copy of the password
;   5. partition menu (from the MBR copy at 0000:0600)
;   6. load the partition VBR to 0000:7C00, check 0x55AA (on failure the
;      MBR is not touched)
;   7. activate: 0x80 only on the chosen entry, write MBR back to LBA 0
;   8. jmp 0000:7C00 with DL = drive, DS:SI -> partition entry at 0x7BE+16*i
; =============================================================================
        bits 16
        org 0x8000

; ---- memory map --------------------------------------
MBR_COPY        equ 0x0600          ; stage1 left the whole MBR here
PTABLE          equ MBR_COPY + 446
VBR_ADDR        equ 0x7C00
CFG             equ 0xC000          ; config sector buffer (512)
SHA_AREA        equ 0xC200          ; sha256 work area (448)
MSG_BUF         equ 0xC400          ; salt(16) + password(32)
HASH_OUT        equ 0xC440          ; 32-byte digest
LINE_BUF        equ 0xC480          ; 96-byte line buffer
STACK_LOW       equ 0x0800          ; free RAM 0x0800..SP is wiped (wipe_secrets)
KBD_HEAD        equ 0x041A          ; BDA keyboard ring buffer
KBD_TAIL        equ 0x041C
KBD_BUF         equ 0x041E          ; 32 bytes, 0x41E..0x43D

; ---- config layout -----------------------------------------------------------
CFG_VERSION     equ CFG + 4
CFG_FLAGS       equ CFG + 5
CFG_GAME_SECS   equ CFG + 6
CFG_SALT        equ CFG + 8
CFG_HASH        equ CFG + 24
CFG_NAMES       equ CFG + 56
CFG_MAX_ATT     equ CFG + 152
CFG_FAIL_DELAY  equ CFG + 153
CFG_DEFAULT     equ CFG + 154
CFG_MENU_TMO    equ CFG + 155
CFG_LOCKOUT     equ CFG + 156     ; u16

NAME_LEN        equ 24
PW_MAX          equ 32
DEF_LOCKOUT     equ 30              ; lockout_sec default (also for 0)
DEF_MENU_TMO    equ 10              ; menu_timeout_sec default

MENU_TOP        equ 5               ; first item row
MENU_COL        equ 4
ITEM_WIDTH      equ 64
ERR_ROW         equ 20

ATTR_NORMAL     equ 0x07
ATTR_TITLE      equ 0x0F
ATTR_SEL        equ 0x70
ATTR_ERR        equ 0x4F
ATTR_HINT       equ 0x08

; =============================================================================
stage2_entry:
        jmp short stage2_start
        ; offset 2: signature, bootcfg uses it to recognise its own stage2
stage2_sig:     db "ZPD-STAGE2"
stage2_start:
        cli
        xor ax, ax
        mov ds, ax
        mov es, ax
        mov ss, ax
        mov sp, 0x7C00
        sti
        cld
        mov [boot_drive], dl

        call load_config

        mov ax, [CFG_GAME_SECS]
        call game_run

        ; the game may leave segment registers / flags changed
        cli
        xor ax, ax
        mov ds, ax
        mov es, ax
        sti
        cld

        mov ax, 0x0003
        int 0x10
        call kbd_flush

        test byte [CFG_FLAGS], 1
        jz .menu
        call password_prompt
.menu:
        call menu_select                ; AL = partition index 0..3
        call boot_partition             ; returns only on error
        jmp .menu

; =============================================================================
; Config
; =============================================================================
load_config:
        mov byte [disk_fn], 0x42
        mov eax, 1
        mov bx, CFG
        mov cx, 1
        call disk_io
        jc .defaults
        cmp dword [CFG], 'ZPDB'
        jne .defaults
        cmp byte [CFG_VERSION], 1
        jne .defaults
        cmp word [CFG+510], 0xAA55
        jne .defaults
        jmp .sanitize
.defaults:
        mov di, CFG
        mov cx, 256
        xor ax, ax
        rep stosw
        mov word [CFG_GAME_SECS], 60
        mov byte [CFG_MAX_ATT], 3
        mov byte [CFG_FAIL_DELAY], 3
        mov byte [CFG_MENU_TMO], DEF_MENU_TMO
        mov word [CFG_LOCKOUT], DEF_LOCKOUT
.sanitize:
        ; config of the first version: bytes 155..157 (menu_timeout_sec,
        ; lockout_sec) all zero -> defaults 10 s / 30 s (same rule as bootcfg)
        mov eax, [CFG_MENU_TMO - 1]
        shr eax, 8
        jnz .s_new
        mov byte [CFG_MENU_TMO], DEF_MENU_TMO
.s_new:
        cmp word [CFG_LOCKOUT], 0
        jne .s0
        mov word [CFG_LOCKOUT], DEF_LOCKOUT
.s0:
        cmp byte [CFG_MAX_ATT], 0
        jne .s1
        mov byte [CFG_MAX_ATT], 3
.s1:    cmp byte [CFG_DEFAULT], 4
        jbe .s2
        mov byte [CFG_DEFAULT], 0
.s2:    ret

; =============================================================================
; Password prompt
; =============================================================================
password_prompt:
        mov byte [attempts], 0
        mov si, msg_pw_title
        call print_str
.again:
        mov si, msg_pw
        call print_str
        call read_password              ; CX = length, text at MSG_BUF+16
        push cx
        mov si, CFG_SALT
        mov di, MSG_BUF
        mov cx, 16
        rep movsb
        pop cx
        add cx, 16
        mov si, MSG_BUF
        mov di, HASH_OUT
        call sha256
        mov si, HASH_OUT
        mov di, CFG_HASH
        mov cx, 32
        repe cmpsb
        pushf
        call wipe_secrets               ; success or failure: no copies left
        popf
        je .ok

        inc byte [attempts]
        mov si, msg_denied
        call print_str
        mov al, [CFG_MAX_ATT]
        sub al, [attempts]
        jbe .lockout
        mov si, msg_left
        call print_str
        xor ah, ah
        call print_dec
        mov si, msg_denied2
        call print_str
        movzx ax, byte [CFG_FAIL_DELAY]
        call wait_seconds
        call kbd_flush
        jmp .again
.lockout:
        mov si, msg_lock1
        call print_str
        mov ax, [CFG_LOCKOUT]
        call print_dec
        mov si, msg_lock2
        call print_str
        mov ax, [CFG_LOCKOUT]
        call wait_seconds
        call kbd_flush
        mov byte [attempts], 0
        jmp .again
.ok:
        mov si, msg_granted
        call print_str
        ret

; read a masked line into MSG_BUF+16. out: CX = length (0..PW_MAX)
read_password:
        xor bx, bx
.key:   xor ah, ah
        int 0x16
        cmp al, 13
        je .enter
        cmp al, 8
        je .bs
        cmp al, 0x20
        jb .key
        cmp al, 0x7E
        ja .key
        cmp bx, PW_MAX
        jae .key
        mov [MSG_BUF+16+bx], al
        inc bx
        mov al, '*'
        call print_char
        jmp .key
.bs:    test bx, bx
        jz .key
        dec bx
        mov byte [MSG_BUF+16+bx], 0
        mov si, str_bs
        call print_str
        jmp .key
.enter: call newline
        mov cx, bx
        ret

; =============================================================================
; Menu
; =============================================================================
; out: AL = selected partition index (0..3)
menu_select:
        ; collect non-empty entries
        xor bx, bx
        xor cx, cx
        mov si, PTABLE
.collect:
        mov al, [si+4]
        test al, al                     ; empty
        jz .skip
        cmp al, 0x05                    ; extended (CHS)
        je .skip
        cmp al, 0x0F                    ; extended (LBA)
        je .skip
        cmp al, 0x85                    ; Linux extended
        je .skip
        mov di, cx
        mov [items+di], bl
        inc cx
.skip:  add si, 16
        inc bx
        cmp bx, 4
        jb .collect
        mov [item_count], cl
        test cl, cl
        jnz .have
        mov si, msg_noparts
        call print_str
        jmp halt

.have:
        cmp byte [menu_ready], 0
        jne .screen
        mov byte [menu_ready], 1
        ; arm the auto-boot countdown (menu_timeout_sec, 0 = wait forever)
        movzx eax, byte [CFG_MENU_TMO]
        test al, al
        jz .no_tmo
        imul eax, eax, 1821
        xor edx, edx
        mov ecx, 100
        div ecx
        mov [tmo_ticks], eax
        call get_ticks
        mov [tmo_start], eax
        mov word [tmo_shown], 0xFFFF
        mov byte [tmo_active], 1
.no_tmo:
        ; preselect: default_partition if non-empty, else the active one, else first
        mov byte [sel], 0
        xor bx, bx
.act:   movzx si, byte [items+bx]
        shl si, 4
        test byte [PTABLE+si], 0x80
        jz .act_n
        mov [sel], bl
.act_n: inc bx
        cmp bl, [item_count]
        jb .act
        mov al, [CFG_DEFAULT]
        test al, al
        jz .screen
        dec al
        xor bx, bx
.def:   cmp [items+bx], al
        jne .def_n
        mov [sel], bl
.def_n: inc bx
        cmp bl, [item_count]
        jb .def

.screen:
        mov ax, 0x0003
        int 0x10
        mov ah, 0x01                    ; hide cursor
        mov cx, 0x2000
        int 0x10
        mov dx, (1 << 8) | 2
        mov bl, ATTR_TITLE
        mov si, msg_title
        call vputs
        mov dx, (3 << 8) | 2
        mov bl, ATTR_NORMAL
        mov si, msg_select
        call vputs
        mov dh, MENU_TOP + 1
        add dh, [item_count]
        mov dl, 2
        mov bl, ATTR_HINT
        mov si, msg_hint
        call vputs

.draw:
        xor bx, bx
.item:  call build_item                 ; BX = item number
        mov dh, MENU_TOP
        add dh, bl
        mov dl, MENU_COL
        push bx
        cmp bl, [sel]
        mov bl, ATTR_NORMAL
        jne .attr
        mov bl, ATTR_SEL
        mov byte [LINE_BUF], '>'
.attr:  mov si, LINE_BUF
        call vputs
        pop bx
        inc bx
        cmp bl, [item_count]
        jb .item

.key:   cmp byte [tmo_active], 0
        je .wait
.poll:  mov ah, 0x01                    ; key pressed? -> cancel countdown
        int 0x16
        jnz .cancel
        call get_ticks
        sub eax, [tmo_start]
        jnc .nowrap
        add eax, 0x1800B0               ; midnight rollover
.nowrap:
        cmp eax, [tmo_ticks]
        jae .expire
        imul eax, eax, 100              ; elapsed whole seconds
        xor edx, edx
        mov ecx, 1821
        div ecx
        movzx ecx, byte [CFG_MENU_TMO]
        sub cx, ax                      ; remaining seconds (>= 1)
        cmp cx, [tmo_shown]
        je .idle
        mov [tmo_shown], cx
        call draw_countdown
.idle:  sti
        hlt
        jmp .poll
.cancel:
        mov byte [tmo_active], 0
        call clear_countdown
.wait:  xor ah, ah
        int 0x16
        cmp al, 13
        je .enter
        cmp ah, 0x48
        je .up
        cmp ah, 0x50
        je .down
        cmp al, '1'                     ; digit = jump to that partition
        jb .wait
        cmp al, '4'
        ja .wait
        sub al, '1'
        xor bx, bx
.dig:   cmp [items+bx], al
        je .dig_ok
        inc bx
        cmp bl, [item_count]
        jb .dig
        jmp .wait
.dig_ok:
        mov [sel], bl
        jmp .draw
.up:    mov al, [sel]
        test al, al
        jnz .up1
        mov al, [item_count]
.up1:   dec al
        mov [sel], al
        jmp .draw
.down:  mov al, [sel]
        inc al
        cmp al, [item_count]
        jb .down1
        xor al, al
.down1: mov [sel], al
        jmp .draw
.expire:
        mov byte [tmo_active], 0
        call clear_countdown
.enter: mov byte [tmo_active], 0
        movzx bx, byte [sel]
        mov al, [items+bx]
        ret

; build the text of menu item BX into LINE_BUF (ITEM_WIDTH chars + NUL)
build_item:
        pusha
        mov di, LINE_BUF
        mov cx, ITEM_WIDTH
        mov al, ' '
        rep stosb
        mov byte [di], 0
        movzx bp, byte [items+bx]       ; bp = partition index
        mov di, LINE_BUF + 2
        mov ax, bp
        add al, '1'
        stosb
        mov ax, '. '                    ; ". " (AL='.', AH=' ')
        stosw
        call put_name_di
.info:
        mov si, bp
        shl si, 4
        test byte [PTABLE+si], 0x80
        jz .done
        mov di, LINE_BUF + 2 + 3 + NAME_LEN + 4
        mov si, str_active
        call strcpy_di
.done:  popa
        ret

; write the display name of partition BP (0..3) at DI, DI advances:
; config name, or "Partition N, type XX"
put_name_di:
        push ax
        push cx
        push si
        mov ax, bp
        mov cl, NAME_LEN
        mul cl
        mov si, ax
        add si, CFG_NAMES
        cmp byte [si], 0
        je .noname
        mov cx, NAME_LEN
.cpy:   lodsb
        test al, al
        jz .done
        cmp al, 0x20
        jb .bad
        cmp al, 0x7E
        jbe .put
.bad:   mov al, '?'
.put:   stosb
        loop .cpy
        jmp .done
.noname:
        mov si, str_partition
        call strcpy_di
        mov ax, bp
        add al, '1'
        stosb
        mov si, str_type
        call strcpy_di
        mov si, bp
        shl si, 4
        mov al, [PTABLE+si+4]
        call hex8_di
.done:  pop si
        pop cx
        pop ax
        ret

; ---- menu auto-boot countdown -------------------------------------------------
; DH = countdown row (two lines below the hint)
countdown_row:
        mov dh, MENU_TOP + 3
        add dh, [item_count]
        ret

; show "Booting <name> in CX s..." on the countdown row
draw_countdown:
        pusha
        mov di, LINE_BUF
        mov si, msg_boot1
        call strcpy_di
        movzx bx, byte [sel]
        movzx bp, byte [items+bx]
        call put_name_di
        mov si, msg_boot2
        call strcpy_di
        mov ax, cx
        call dec_di
        mov si, msg_boot3
        call strcpy_di
        jmp cd_pad

; erase the countdown row
clear_countdown:
        pusha
        mov di, LINE_BUF
cd_pad: mov cx, LINE_BUF + 76
        sub cx, di
        jbe .nul
        mov al, ' '
        rep stosb
.nul:   mov byte [di], 0
        call countdown_row
        mov dl, 2
        mov bl, ATTR_NORMAL
        mov si, LINE_BUF
        call vputs
        popa
        ret

; =============================================================================
; Activation + chainload.  AL = partition index (0..3). Returns only on error.
; =============================================================================
boot_partition:
        mov [boot_idx], al
        ; read and check the partition boot sector FIRST: if it is unreadable
        ; or has no 0x55AA, the MBR (boot flags) on disk is left untouched
        movzx si, al
        shl si, 4
        mov eax, [PTABLE+si+8]
        mov byte [disk_fn], 0x42
        mov bx, VBR_ADDR
        mov cx, 1
        call disk_io
        jc .rerr
        cmp word [VBR_ADDR+510], 0xAA55
        jne .nosig
        ; boot flags: 0x80 only on the chosen entry
        mov al, [boot_idx]
        mov si, PTABLE
        xor bx, bx
.flag:  mov byte [si], 0x00
        cmp bl, al
        jne .flag_n
        mov byte [si], 0x80
.flag_n:
        add si, 16
        inc bx
        cmp bx, 4
        jb .flag
        ; write MBR back to LBA 0
        mov byte [disk_fn], 0x43
        xor eax, eax
        mov bx, MBR_COPY
        mov cx, 1
        call disk_io
        jnc .written
        mov [err_code], ah
        mov di, LINE_BUF
        mov si, msg_werr1
        call strcpy_di
        mov al, [err_code]
        call hex8_di
        mov si, msg_werr2
        call strcpy_di
        call show_error                 ; wait key, then boot anyway
.written:
        ; hand over
        mov ax, 0x0003
        int 0x10
        mov ah, 0x01
        mov cx, 0x0607
        int 0x10
        call wipe_secrets               ; clean stack + keyboard buffer for the OS
        movzx si, byte [boot_idx]
        shl si, 4
        add si, PTABLE
        mov dl, [boot_drive]
        xor ax, ax
        mov ds, ax
        mov es, ax
        jmp 0x0000:VBR_ADDR

.rerr:  mov [err_code], ah
        mov di, LINE_BUF
        mov si, msg_rerr1
        call strcpy_di
        mov al, [err_code]
        call hex8_di
        mov si, msg_rerr2
        call strcpy_di
        call put_part_no
        mov si, msg_anykey
        call strcpy_di
        jmp show_error                  ; returns to the menu
.nosig: mov di, LINE_BUF
        mov si, msg_nosig1
        call strcpy_di
        call put_part_no
        mov si, msg_nosig2
        call strcpy_di
        jmp show_error

put_part_no:
        mov al, [boot_idx]
        add al, '1'
        stosb
        ret

; show the text being built at LINE_BUF (DI = end) on ERR_ROW, wait for a key
show_error:
        mov byte [di], 0
        mov dx, (ERR_ROW << 8) | 2
        mov bl, ATTR_ERR
        mov si, LINE_BUF
        call vputs
        call kbd_flush
        xor ah, ah
        int 0x16
        ret

; =============================================================================
; Disk I/O. in: [disk_fn] = 42h/43h, EAX = LBA, BX = buffer (seg 0), CX = count
; out: CF set on error, AH = BIOS status. Retries 3 times.
; =============================================================================
disk_io:
        push si
        push di
        push dx
        mov di, 3
.try:   mov byte [dap], 0x10
        mov byte [dap+1], 0
        mov [dap+2], cx
        mov [dap+4], bx
        mov word [dap+6], 0
        mov [dap+8], eax
        mov dword [dap+12], 0
        push eax
        mov si, dap
        mov dl, [boot_drive]
        mov ah, [disk_fn]
        xor al, al                      ; AH=43h: AL=0, no verify
        int 0x13
        jnc .ok
        mov [disk_status], ah
        xor ah, ah                      ; reset
        mov dl, [boot_drive]
        int 0x13
        pop eax
        dec di
        jnz .try
        mov ah, [disk_status]
        stc
        jmp .out
.ok:    pop eax
        xor ah, ah                      ; also clears CF
.out:   pop dx
        pop di
        pop si
        ret

; =============================================================================
; Helpers
; =============================================================================
; teletype print of NUL-terminated DS:SI
print_str:
        pusha
.l:     lodsb
        test al, al
        jz .d
        call print_char
        jmp .l
.d:     popa
        ret

print_char:
        pusha
        mov ah, 0x0E
        mov bx, 0x0007
        int 0x10
        popa
        ret

newline:
        push si
        mov si, str_crlf
        call print_str
        pop si
        ret

; print AX as unsigned decimal
print_dec:
        pusha
        mov bx, 10
        xor cx, cx
.div:   xor dx, dx
        div bx
        push dx
        inc cx
        test ax, ax
        jnz .div
.out:   pop ax
        add al, '0'
        call print_char
        loop .out
        popa
        ret

; copy NUL-terminated SI to DI (without NUL), DI advances
strcpy_di:
        push ax
.l:     lodsb
        test al, al
        jz .d
        stosb
        jmp .l
.d:     pop ax
        ret

; AX as unsigned decimal at DI, DI advances
dec_di:
        push ax
        push bx
        push cx
        push dx
        mov bx, 10
        xor cx, cx
.div:   xor dx, dx
        div bx
        push dx
        inc cx
        test ax, ax
        jnz .div
.out:   pop ax
        add al, '0'
        stosb
        loop .out
        pop dx
        pop cx
        pop bx
        pop ax
        ret

; AL as two hex digits at DI, DI advances
hex8_di:
        push ax
        push bx
        mov ah, al
        shr al, 4
        call .nib
        mov al, ah
        and al, 0x0F
        call .nib
        pop bx
        pop ax
        ret
.nib:   movzx bx, al
        mov al, [hex_digits+bx]
        stosb
        ret

; write NUL-terminated SI to text VRAM at row DH, col DL, attribute BL
vputs:
        pusha
        push es
        mov ax, 0xB800
        mov es, ax
        movzx ax, dh
        imul ax, ax, 80
        movzx cx, dl
        add ax, cx
        shl ax, 1
        mov di, ax
        mov ah, bl
.l:     lodsb
        test al, al
        jz .d
        stosw
        jmp .l
.d:     pop es
        popa
        ret

; drain the BIOS keyboard queue, then reset head/tail and zero the ring
; buffer itself (0x41E..0x43D): INT 16h only moves the head, the typed
; characters (password!) would otherwise stay in the BDA
kbd_flush:
        pusha
.l:     mov ah, 0x01
        int 0x16
        jz .d
        xor ah, ah
        int 0x16
        jmp .l
.d:     cli
        mov word [KBD_HEAD], KBD_BUF - 0x400
        mov word [KBD_TAIL], KBD_BUF - 0x400
        mov di, KBD_BUF
        mov cx, 16
        xor ax, ax
        rep stosw
        sti
        popa
        ret

wipe_secrets:
        pusha
        call kbd_flush                  ; first: its INT 16h frames land below SP
        xor ax, ax
        mov di, SHA_AREA
        mov cx, (LINE_BUF - SHA_AREA) / 2
        rep stosw
        mov di, STACK_LOW               ; everything below our own frame is free
        mov cx, sp
        sub cx, di
        shr cx, 1
        rep stosw
        popa
        ret

; wait AX seconds using BIOS ticks (18.2065 Hz), handles midnight rollover
wait_seconds:
        pushad
        movzx eax, ax
        imul eax, eax, 1821
        xor edx, edx
        mov ecx, 100
        div ecx
        mov esi, eax                    ; ticks to wait
        call get_ticks
        mov edi, eax                    ; start
.l:     sti
        hlt
        call get_ticks
        sub eax, edi
        jnc .nw
        add eax, 0x1800B0               ; ticks per day
.nw:    cmp eax, esi
        jb .l
        popad
        ret

; EAX = BIOS tick count (clobbers CX, DX)
get_ticks:
        xor ah, ah
        int 0x1A
        mov ax, cx
        shl eax, 16
        mov ax, dx
        ret

halt:
        mov si, msg_halt
        call print_str
.h:     sti
        hlt
        jmp .h

; =============================================================================
; Data
; =============================================================================
boot_drive:     db 0x80
disk_fn:        db 0x42
disk_status:    db 0
err_code:       db 0
attempts:       db 0
boot_idx:       db 0
item_count:     db 0
sel:            db 0
menu_ready:     db 0
tmo_active:     db 0
tmo_shown:      dw 0
        align 4
tmo_start:      dd 0
tmo_ticks:      dd 0
items:          db 0, 0, 0, 0
        align 4
dap:            times 16 db 0

hex_digits:     db "0123456789ABCDEF"
str_crlf:       db 13, 10, 0
str_bs:         db 8, ' ', 8, 0
str_partition:  db "Partition ", 0
str_type:       db ", type ", 0
str_active:     db "(active)", 0

msg_pw_title:   db 13, 10, "  ZPD Boot Manager - access control", 13, 10, 13, 10, 0
msg_pw:         db "  Password: ", 0
msg_denied:     db "  Access denied.", 0
msg_left:       db " Attempts left: ", 0
msg_denied2:    db 13, 10, 13, 10, 0
msg_lock1:      db 13, 10, "  Too many failed attempts. Locked for ", 0
msg_lock2:      db " seconds.", 13, 10, 13, 10, 0
msg_granted:    db "  Access granted.", 13, 10, 0

msg_title:      db "ZPD Boot Manager", 0
msg_select:     db "Select a partition to boot:", 0
msg_hint:       db "Up/Down or 1-4: select    Enter: activate and boot", 0
msg_noparts:    db 13, 10, "  No partitions in the partition table.", 13, 10, 0
msg_boot1:      db "Booting ", 0
msg_boot2:      db " in ", 0
msg_boot3:      db " s... (any key stops the countdown)", 0
msg_halt:       db "  System halted.", 13, 10, 0

msg_werr1:      db "Warning: MBR write failed (BIOS error 0x", 0
msg_werr2:      db "). Press any key to boot anyway.", 0
msg_rerr1:      db "Disk error 0x", 0
msg_rerr2:      db " reading boot sector of partition ", 0
msg_anykey:     db ". Press any key.", 0
msg_nosig1:     db "Partition ", 0
msg_nosig2:     db ": no boot signature 0x55AA in its boot sector. Press any key.", 0

; =============================================================================
%include "sha256.asm"

%ifdef USE_GAME_STUB
%include "game_stub.asm"
%else
%include "game.asm"
%endif

stage2_end:
        ; assert: stage2 must fit into 32 sectors (16384 bytes)
        times -((stage2_end - $$) > 16384) db 0
