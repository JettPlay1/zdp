game_run:
        push si
        push di
        push bp
        push dx
        push bx
        push cx
        test ax, ax
        jnz .have
        mov ax, 60
.have:
        mov [game_stub_secs], ax
        push ax
        mov ax, 0x0003
        int 0x10
        mov si, game_stub_msg
        call print_str
        pop ax
        call print_dec
        mov si, game_stub_msg2
        call print_str
        mov ax, [game_stub_secs]
        call wait_seconds
        xor ax, ax
        pop cx
        pop bx
        pop dx
        pop bp
        pop di
        pop si
        ret

game_stub_secs: dw 0
game_stub_msg:  db 13, 10, "   ===  GAME  ===", 13, 10, 13, 10
                db "   (game stub: real game.asm not built in)", 13, 10
                db "   Waiting ", 0
game_stub_msg2: db " seconds...", 13, 10, 0
