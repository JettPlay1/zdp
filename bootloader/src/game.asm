GAME_PADX       equ 4           ; = max horizontal step of a sprite per frame
GAME_PADY       equ 6           ; = vertical step of the alien grid
GAME_COLS       equ 8
%ifndef GAME_ROWS
GAME_ROWS       equ 5           ; may be overridden (-DGAME_ROWS=1) for tests
%endif
GAME_NALIENS    equ GAME_COLS*GAME_ROWS
GAME_CELLW      equ 24          ; 16 px sprite + 2*PADX
GAME_CELLH      equ 14          ; 8 px sprite + PADY
GAME_DX         equ 4           ; alien march step
GAME_PY         equ 184         ; player sprite top row
GAME_GROUND     equ 194         ; ground line row
GAME_TOP        equ 8           ; first row of the play field
GAME_GX0        equ (320 - (GAME_COLS-1)*GAME_CELLW - 16) / 2
GAME_GY0        equ 24
GAME_NBOMBS     equ 3
GAME_BULLET_V   equ 6
GAME_BOMB_V     equ 3
GAME_PLAYER_V   equ 4

; -----------------------------------------------------------------------------
game_run:
        pushad
        push ds
        push es
        cld
        push cs
        pop ds
        test ax, ax
        jnz .secs_ok
        mov ax, 60
.secs_ok:
        ; total ticks = round(seconds * 18.2065)
        movzx eax, ax
        mov ecx, 182065
        mul ecx
        add eax, 5000
        adc edx, 0
        mov ecx, 10000
        div ecx
        mov [game_total], eax

        mov ax, 0x0013                  ; VGA 320x200x256
        int 0x10
        mov ax, 0x0305                  ; fast typematic: 250 ms, 30 cps
        xor bx, bx
        int 0x16
        mov ax, 0xA000
        mov es, ax

        mov ah, 0x00                    ; start tick
        int 0x1A
        mov ax, cx
        shl eax, 16
        mov ax, dx
        mov [game_start], eax
        mov [game_last], eax
        xor eax, eax
        mov [game_wrap], eax
        mov [game_prev], eax
        mov [game_score], ax
        mov ax, dx                      ; PRNG seed from tick counter
        or ax, ax
        jnz .seed_ok
        inc ax
.seed_ok:
        mov [game_rng], ax
        mov byte [game_wave], 1
        call game_reset_wave

.loop:
        call game_wait_frame            ; EAX = elapsed ticks
        mov ebx, [game_total]
        sub ebx, eax
        jbe .over
        mov eax, ebx                    ; remaining seconds = ceil(rem/18.2065)
        mov ecx, 10000
        mul ecx
        add eax, 182064
        adc edx, 0
        mov ecx, 182065
        div ecx
        mov [game_secs], ax

        call game_retrace
        call game_input
        cmp byte [game_flash], 0
        je .play
        dec byte [game_flash]
        jnz .hud
        call game_reset_wave            ; flash over: restart the wave
        jmp .hud
.play:
        call game_erase_shots
        call game_move_player
        call game_update_bullet
        call game_update_bombs
        cmp byte [game_flash], 0
        jne .hud
        call game_march
        cmp byte [game_flash], 0
        jne .hud
        call game_spawn_bomb
        call game_draw_all
.hud:
        call game_hud
        jmp .loop

.over:
        mov word [game_secs], 0
        call game_hud
        mov dx, 0x0C10                  ; row 12, col 16
        call game_setcur
        mov byte [game_tcol], 14
        mov si, game_s_over
        call game_puts
        call game_ticks                 ; show "TIME UP" for ~1 s
        add eax, 18
        mov [game_prev], eax
.wait_end:
        sti
        hlt
        call game_ticks
        cmp eax, [game_prev]
        jb .wait_end
.drain:
        mov ah, 0x01                    ; drop keys pressed during the game
        int 0x16
        jz .drained
        mov ah, 0x00
        int 0x16
        jmp .drain
.drained:
        mov ax, 0x0305                  ; default typematic: 500 ms, 10.9 cps
        mov bx, 0x010B
        int 0x16
        pop es
        pop ds
        popad
        mov ax, [cs:game_score]
        ret

; -----------------------------------------------------------------------------
; game_ticks: EAX = ticks elapsed since game start (handles midnight wrap)
game_ticks:
        push cx
        push dx
        mov ah, 0x00
        int 0x1A
        mov ax, cx
        shl eax, 16
        mov ax, dx
        cmp eax, [game_last]
        jae .nowrap
        add dword [game_wrap], 0x1800B0 ; ticks per day
.nowrap:
        mov [game_last], eax
        add eax, [game_wrap]
        sub eax, [game_start]
        pop dx
        pop cx
        ret

; game_wait_frame: wait for the next BIOS tick, EAX = elapsed ticks
game_wait_frame:
        call game_ticks
        cmp eax, [game_prev]
        jne .done
        sti
        hlt
        jmp game_wait_frame
.done:
        mov [game_prev], eax
        ret

; game_retrace: wait for the start of the vertical retrace
game_retrace:
        mov dx, 0x03DA
.in_vr:
        in al, dx
        test al, 8
        jnz .in_vr
.no_vr:
        in al, dx
        test al, 8
        jz .no_vr
        ret

; -----------------------------------------------------------------------------
; game_input: drain the keyboard buffer
game_input:
        mov ah, 0x01
        int 0x16
        jz .done
        mov ah, 0x00
        int 0x16
        cmp ah, 0x4B
        je .left
        cmp ah, 0x4D
        je .right
        cmp al, ' '
        jne game_input
        mov byte [game_fire], 1
        jmp game_input
.left:
        mov byte [game_tapl], 1
        jmp game_input
.right:
        mov byte [game_tapr], 1
        jmp game_input
.done:
        ; key state: last scan code of the keyboard controller.  Only read it
        ; when the output buffer is empty (OBF clear), so we never take a
        ; byte away from the BIOS INT 9 handler.
        cli
        in al, 0x64
        test al, 1
        jnz .keep
        in al, 0x60
        cmp al, 0xE0                    ; prefix of the arrow keys: no news
        je .keep
        mov [game_lastsc], al
.keep:
        sti
        ret

; -----------------------------------------------------------------------------
; game_reset_wave: fresh alien grid, player in the middle, clear play field
game_reset_wave:
        mov di, game_alive
        mov cx, GAME_NALIENS
.fill:
        mov byte [di], 1
        inc di
        loop .fill
        mov byte [game_count], GAME_NALIENS
        mov word [game_gx], GAME_GX0
        mov word [game_gy], GAME_GY0
        mov word [game_dir], GAME_DX
        mov byte [game_anim], 0
        mov byte [game_stepcnt], 1
        mov word [game_px], (320-16)/2
        xor ax, ax
        mov [game_bon], al
        mov [game_fire], al
        mov [game_tapl], al
        mov [game_tapr], al
        mov [game_seenl], al
        mov [game_seenr], al
        mov [game_flash], al
        mov di, game_bomby
        mov cx, GAME_NBOMBS
.bombs:
        mov [di], ax
        add di, 2
        loop .bombs
        ; clear play field, draw ground, force HUD redraw
        xor cx, cx
        mov dx, GAME_TOP
        mov si, 320
        mov bx, 200-GAME_TOP
        xor al, al
        call game_rect
        mov dx, GAME_GROUND
        mov bx, 1
        mov al, 2
        call game_rect
        mov word [game_lastsec], 0xFFFF
        call game_draw_all
        ret

; game_next_wave: wave cleared
game_next_wave:
        inc byte [game_wave]
        jmp game_reset_wave

; game_die: player hit -> red flash, wave restarts when the flash ends
game_die:
        xor cx, cx
        mov dx, GAME_TOP
        mov si, 320
        mov bx, 200-GAME_TOP
        mov al, 12
        call game_rect
        mov byte [game_flash], 6
        ret

; -----------------------------------------------------------------------------
; game_erase_shots: remove bullet and bombs from the screen
game_erase_shots:
        xor al, al
        call game_draw_shots
        ret

; game_draw_shots: AL = 0 erase, otherwise draw with own colours
game_draw_shots:
        mov ah, al
        cmp byte [game_bon], 0
        je .bombs
        mov cx, [game_bx]
        mov dx, [game_by]
        mov si, 1
        mov bx, 4
        mov al, 15
        and al, ah
        call game_rect
.bombs:
        xor di, di
.b:
        mov dx, [game_bomby+di]
        or dx, dx
        jz .next
        mov cx, [game_bombx+di]
        mov si, 2
        mov bx, 4
        mov al, 14
        and al, ah
        call game_rect
.next:
        add di, 2
        cmp di, GAME_NBOMBS*2
        jb .b
        ret

; -----------------------------------------------------------------------------
; Moves while the arrow is held (last scan code = its make code).  Without
; the key held, a press event from the INT 16h buffer moves one step only if
; the key was not held in the previous frame (a tap shorter than a frame);
; after a release, stale typematic events are ignored -> no inertia.
game_move_player:
        mov ax, [game_px]
        mov bl, [game_lastsc]
        mov bh, [game_tapl]
        mov byte [game_tapl], 0
        mov cl, 0x4B
        mov si, game_seenl
        call game_key_active
        jnc .r
        sub ax, GAME_PLAYER_V
        cmp ax, GAME_PADX
        jge .r
        mov ax, GAME_PADX
.r:
        mov bh, [game_tapr]
        mov byte [game_tapr], 0
        mov cl, 0x4D
        mov si, game_seenr
        call game_key_active
        jnc .set
        add ax, GAME_PLAYER_V
        cmp ax, 320-16-GAME_PADX
        jle .set
        mov ax, 320-16-GAME_PADX
.set:
        mov [game_px], ax
        cmp byte [game_fire], 0
        je .ret
        mov byte [game_fire], 0
        cmp byte [game_bon], 0
        jne .ret
        mov byte [game_bon], 1
        add ax, 7
        mov [game_bx], ax
        mov word [game_by], GAME_PY-4
.ret:
        ret

; game_key_active: BL = last scan code, CL = make code of the key,
; BH = press event seen in the INT 16h buffer this frame, SI -> "held in the
; previous frame" flag (updated).  Out: CF = 1 -> move this frame.
game_key_active:
        cmp bl, cl
        jne .up
        mov byte [si], 1                ; held
        stc
        ret
.up:
        cmp byte [si], 0
        mov byte [si], 0
        jne .no                         ; just released: ignore stale events
        cmp bh, 1                       ; CF = (BH < 1) -> invert below
        cmc
        ret
.no:
        clc
        ret

; -----------------------------------------------------------------------------
; game_update_bullet: move the shot, test for an alien hit
game_update_bullet:
        cmp byte [game_bon], 0
        je .ret
        mov ax, [game_by]
        sub ax, GAME_BULLET_V
        mov [game_by], ax
        cmp ax, GAME_TOP+2
        jl .off
        ; column
        mov ax, [game_bx]
        sub ax, [game_gx]
        js .ret
        xor dx, dx
        mov cx, GAME_CELLW
        div cx
        cmp ax, GAME_COLS
        jae .ret
        cmp dx, 16
        jae .ret
        mov bx, ax                      ; BX = column
        ; row
        mov ax, [game_by]
        sub ax, [game_gy]
        js .ret
        xor dx, dx
        mov cx, GAME_CELLH
        div cx
        cmp ax, GAME_ROWS
        jae .ret
        cmp dx, 8
        jae .ret
        mov di, ax                      ; DI = row
        shl ax, 3
        add ax, bx
        mov si, ax                      ; SI = index
        cmp byte [game_alive+si], 0
        je .ret
        ; hit
        mov byte [game_alive+si], 0
        dec byte [game_count]
        mov byte [game_bon], 0
        movzx ax, byte [game_rowpts+di]
        add [game_score], ax
        ; erase the alien box
        mov ax, bx
        mov cx, GAME_CELLW
        mul cx
        add ax, [game_gx]
        mov cx, ax
        mov ax, di
        mov dx, GAME_CELLH
        mul dx
        add ax, [game_gy]
        mov dx, ax
        xor al, al
        call game_sprite
        cmp byte [game_count], 0
        jne .ret
        call game_next_wave
        ret
.off:
        mov byte [game_bon], 0
.ret:
        ret

; -----------------------------------------------------------------------------
; game_update_bombs: move bombs, test for a player hit
game_update_bombs:
        xor di, di
.b:
        mov ax, [game_bomby+di]
        or ax, ax
        jz .next
        add ax, GAME_BOMB_V
        cmp ax, GAME_GROUND-6
        jle .alive
        xor ax, ax                      ; reached the ground
.alive:
        mov [game_bomby+di], ax
        cmp ax, GAME_PY-4
        jle .next
        mov cx, [game_bombx+di]
        mov dx, [game_px]
        add cx, 2
        cmp cx, dx
        jle .next
        add dx, 16+2
        cmp cx, dx
        jge .next
        call game_die
        ret
.next:
        add di, 2
        cmp di, GAME_NBOMBS*2
        jb .b
        ret

; -----------------------------------------------------------------------------
; game_march: move the alien grid one step every few frames
game_march:
%ifdef GAME_TEST_STILL
        ret                             ; test build (-DGAME_TEST_STILL): aliens do not march
%endif
        dec byte [game_stepcnt]
        jnz .ret
        ; delay = count/8 + 1 - min(wave-1, 3), at least 1
        mov al, [game_count]
        shr al, 3
        inc al
        mov ah, [game_wave]
        dec ah
        cmp ah, 3
        jbe .w
        mov ah, 3
.w:
        sub al, ah
        jg .d
        mov al, 1
.d:
        mov [game_stepcnt], al
        xor byte [game_anim], 8
        ; min/max alive column, max alive row
        mov bl, GAME_COLS               ; BL = min col
        xor bh, bh                      ; BH = max col
        xor dh, dh                      ; DH = max row
        xor si, si
.scan:
        cmp byte [game_alive+si], 0
        je .snext
        mov ax, si
        mov cl, al
        and cl, GAME_COLS-1
        shr al, 3
        cmp cl, bl
        jae .c1
        mov bl, cl
.c1:
        cmp cl, bh
        jbe .c2
        mov bh, cl
.c2:
        cmp al, dh
        jbe .snext
        mov dh, al
.snext:
        inc si
        cmp si, GAME_NALIENS
        jb .scan
        mov cx, [game_dir]
        test cx, cx
        js .left
        movzx ax, bh                    ; right edge after the step
        imul ax, ax, GAME_CELLW
        add ax, [game_gx]
        add ax, 16
        add ax, cx
        cmp ax, 320-GAME_PADX
        jg .down
        jmp .side
.left:
        movzx ax, bl
        imul ax, ax, GAME_CELLW
        add ax, [game_gx]
        add ax, cx
        cmp ax, GAME_PADX
        jl .down
.side:
        add [game_gx], cx
        ret
.down:
        neg word [game_dir]
        add word [game_gy], GAME_PADY
        movzx ax, dh                    ; bottom of the lowest alien row
        imul ax, ax, GAME_CELLH
        add ax, [game_gy]
        add ax, 8
        cmp ax, GAME_PY
        jle .ret
        call game_die
.ret:
        ret

; -----------------------------------------------------------------------------
; game_spawn_bomb: sometimes drop a bomb from the lowest alien of a column
game_spawn_bomb:
%ifdef GAME_TEST_STILL
        ret                             ; test build: no bombs
%endif
        call game_rand
        mov bx, ax
        mov al, [game_wave]             ; chance per frame: (wave+1)/32, max 1/4
        inc al
        cmp al, 8
        jbe .chance
        mov al, 8
.chance:
        and bl, 31
        cmp bl, al
        jae .ret
        xor di, di                      ; free slot?
.slot:
        cmp word [game_bomby+di], 0
        je .found
        add di, 2
        cmp di, GAME_NBOMBS*2
        jb .slot
        ret
.found:
        mov cl, bh
        and cl, GAME_COLS-1             ; CL = column
        mov ch, GAME_COLS               ; columns to try
.col:
        mov al, GAME_ROWS-1
.row:
        movzx si, al
        shl si, 3
        add si, cx
        and si, 0x3F                    ; drop CH from the index
        cmp byte [game_alive+si], 0
        jne .shoot
        dec al
        jns .row
        inc cl
        and cl, GAME_COLS-1
        dec ch
        jnz .col
        ret
.shoot:
        movzx dx, al
        imul dx, dx, GAME_CELLH
        add dx, [game_gy]
        add dx, 8
        mov [game_bomby+di], dx
        movzx ax, cl
        imul ax, ax, GAME_CELLW
        add ax, [game_gx]
        add ax, 7
        mov [game_bombx+di], ax
.ret:
        ret

; game_rand: AX = next value of a 16-bit Galois LFSR (taps 0xB400),
; clocked 16 times per call
game_rand:
        push cx
        mov ax, [game_rng]
        mov cx, 16
.step:
        shr ax, 1
        jnc .nox
        xor ax, 0xB400
.nox:
        loop .step
        mov [game_rng], ax
        pop cx
        ret

; -----------------------------------------------------------------------------
; game_draw_all: aliens, player, bullet, bombs
game_draw_all:
        xor si, si                      ; alien index
        xor di, di                      ; row
        mov dx, [game_gy]
.row:
        mov cx, [game_gx]
        mov bl, GAME_COLS
.col:
        cmp byte [game_alive+si], 0
        je .skip
        push si
        mov al, [game_rowcol+di]
        movzx si, byte [game_rowbmp+di]
        add si, game_bmp_aliens
        movzx bp, byte [game_anim]
        add si, bp
        call game_sprite
        pop si
.skip:
        add cx, GAME_CELLW
        inc si
        dec bl
        jnz .col
        add dx, GAME_CELLH
        inc di
        cmp di, GAME_ROWS
        jb .row
        ; player
        mov cx, [game_px]
        mov dx, GAME_PY
        mov si, game_bmp_player
        mov al, 10
        call game_sprite
        mov al, 0xFF
        call game_draw_shots
        ret

; -----------------------------------------------------------------------------
; game_sprite: draw an 8x8 bitmap (each bit = 2 pixels -> 16x8) at CX,DX
; with colour AL (0 = erase), including the black PADX/PADY margins.
; SI = bitmap.  Preserves all registers.
game_sprite:
        pusha
        mov bl, al
        mov ax, dx
        sub ax, GAME_PADY
        mov dx, 320
        mul dx
        add ax, cx
        sub ax, GAME_PADX
        mov di, ax
        mov dx, GAME_PADY
        xor al, al
.top:
        mov cx, 16+2*GAME_PADX
        rep stosb
        add di, 320-16-2*GAME_PADX
        dec dx
        jnz .top
        mov dx, 8
.row:
        mov ah, [si]
        inc si
        xor al, al
        mov cx, GAME_PADX
        rep stosb
        mov cx, 8
.bit:
        shl ah, 1
        sbb al, al
        and al, bl
        stosb
        stosb
        loop .bit
        xor al, al
        mov cx, GAME_PADX
        rep stosb
        add di, 320-16-2*GAME_PADX
        dec dx
        jnz .row
        popa
        ret

; game_rect: fill rectangle CX=x, DX=y, SI=width, BX=height, AL=colour
game_rect:
        pusha
        push ax
        mov ax, 320
        mul dx
        add ax, cx
        mov di, ax
        pop ax
.r:
        mov cx, si
        push di
        rep stosb
        pop di
        add di, 320
        dec bx
        jnz .r
        popa
        ret

; -----------------------------------------------------------------------------
; game_hud: top line "TIME nn   WAVE n   SCORE nnnnn" (redrawn on change)
game_hud:
        mov ax, [game_secs]
        cmp ax, [game_lastsec]
        jne .draw
        mov ax, [game_score]
        cmp ax, [game_lastscore]
        jne .draw
        ret
.draw:
        mov ax, [game_secs]
        mov [game_lastsec], ax
        mov ax, [game_score]
        mov [game_lastscore], ax
        mov dx, 0x0001
        call game_setcur
        mov byte [game_tcol], 7
        mov si, game_s_time
        call game_puts
        mov byte [game_tcol], 15
        mov ax, [game_secs]
        mov cx, 2
        call game_putdec
        mov al, ' '
        call game_putc
        call game_putc
        mov dx, 0x000F
        call game_setcur
        mov byte [game_tcol], 7
        mov si, game_s_wave
        call game_puts
        mov byte [game_tcol], 15
        movzx ax, byte [game_wave]
        mov cx, 1
        call game_putdec
        mov dx, 0x001C
        call game_setcur
        mov byte [game_tcol], 7
        mov si, game_s_score
        call game_puts
        mov byte [game_tcol], 14
        mov ax, [game_score]
        mov cx, 5
        call game_putdec
        ret

; game_setcur: DH = row, DL = column
game_setcur:
        pusha
        mov ah, 0x02
        xor bh, bh
        int 0x10
        popa
        ret

; game_putc: AL = character, colour [game_tcol]
game_putc:
        pusha
        mov ah, 0x0E
        xor bh, bh
        mov bl, [game_tcol]
        int 0x10
        popa
        ret

; game_puts: SI = NUL-terminated string
game_puts:
        lodsb
        or al, al
        jz .done
        call game_putc
        jmp game_puts
.done:
        ret

; game_putdec: AX = value, CX = minimal number of digits
game_putdec:
        pusha
        mov bx, 10
        xor di, di
.div:
        xor dx, dx
        div bx
        push dx
        inc di
        or ax, ax
        jnz .div
        cmp di, cx
        jb .div
.out:
        pop ax
        add al, '0'
        call game_putc
        dec di
        jnz .out
        popa
        ret

; -----------------------------------------------------------------------------
; data
game_s_time:    db "TIME ", 0
game_s_wave:    db "WAVE ", 0
game_s_score:   db "SCORE ", 0
game_s_over:    db "TIME UP!", 0

game_rowbmp:    db 0, 16, 16, 32, 32    ; bitmap offset per row
game_rowcol:    db 13, 11, 11, 9, 9     ; colour per row
game_rowpts:    db 30, 20, 20, 10, 10   ; points per row

game_bmp_aliens:
        ; squid, frames 0 and 1
        db 00011000b, 00111100b, 01111110b, 11011011b
        db 11111111b, 00100100b, 01011010b, 10100101b
        db 00011000b, 00111100b, 01111110b, 11011011b
        db 11111111b, 01011010b, 10000001b, 01000010b
        ; crab
        db 00100100b, 10011001b, 10111101b, 11011011b
        db 11111111b, 01111110b, 00100100b, 01000010b
        db 00100100b, 00011000b, 00111100b, 01011010b
        db 11111111b, 10111101b, 10100101b, 00100100b
        ; octopus
        db 00111100b, 01111110b, 11111111b, 10011001b
        db 11111111b, 00100100b, 01011010b, 10000001b
        db 00111100b, 01111110b, 11111111b, 10011001b
        db 11111111b, 01100110b, 11011011b, 00100100b
game_bmp_player:
        db 00011000b, 00011000b, 00111100b, 01111110b
        db 11111111b, 11111111b, 11111111b, 11111111b

game_total:     dd 0
game_start:     dd 0
game_last:      dd 0
game_wrap:      dd 0
game_prev:      dd 0
game_secs:      dw 0
game_lastsec:   dw 0
game_score:     dw 0
game_lastscore: dw 0
game_rng:       dw 1
game_gx:        dw 0
game_gy:        dw 0
game_dir:       dw 0
game_px:        dw 0
game_bx:        dw 0
game_by:        dw 0
game_bombx:     times GAME_NBOMBS dw 0
game_bomby:     times GAME_NBOMBS dw 0
game_alive:     times GAME_NALIENS db 0
game_count:     db 0
game_wave:      db 0
game_anim:      db 0
game_stepcnt:   db 0
game_bon:       db 0
game_fire:      db 0
game_tapl:      db 0
game_tapr:      db 0
game_seenl:     db 0
game_seenr:     db 0
game_lastsc:    db 0
game_flash:     db 0
game_tcol:      db 15
