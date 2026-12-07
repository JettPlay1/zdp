%macro SWAP32 0
        xchg al, ah
        rol eax, 16
        xchg al, ah
%endmacro

sha256:
        pushad
        push di
        ; H = initial hash values
        push si
        push cx
        mov si, sha_h0
        mov di, sha_h
        mov cx, 8
        rep movsd
        ; zero 128-byte padding buffer
        mov di, sha_buf
        mov cx, 32
        xor eax, eax
        rep stosd
        pop cx
        pop si
        ; copy message, append 0x80
        mov di, sha_buf
        push cx
        rep movsb
        pop cx
        mov byte [di], 0x80
        ; one block if len <= 55, else two
        mov bx, 64
        cmp cx, 56
        jb .one
        mov bx, 128
.one:
        ; message length in bits, big-endian, in the last 8 bytes (fits 16 bits)
        mov ax, cx
        shl ax, 3
        xchg al, ah
        mov [sha_buf+bx-2], ax
        mov si, sha_buf
        call sha256_block
        cmp bx, 128
        jne .out
        mov si, sha_buf+64
        call sha256_block
.out:
        pop di
        mov si, sha_h
        mov cx, 8
.o:     lodsd
        SWAP32
        stosd
        loop .o
        ; wipe the whole work area: padded message (salt + password), the
        ; message schedule W (byte-swapped password), working variables, H
        mov di, SHA_AREA
        mov cx, SHA_AREA_SIZE / 4
        xor eax, eax
        rep stosd
        popad
        ret

; process one 64-byte block at DS:SI, update sha_h
sha256_block:
        pushad
        ; W[0..15]
        xor bx, bx
.w1:    mov eax, [si+bx]
        SWAP32
        mov [sha_w+bx], eax
        add bx, 4
        cmp bx, 64
        jb .w1
        ; W[16..63]
.w2:    mov eax, [sha_w+bx-15*4]        ; s0
        mov ecx, eax
        ror ecx, 7
        mov edx, eax
        ror edx, 18
        xor ecx, edx
        shr eax, 3
        xor ecx, eax
        mov eax, [sha_w+bx-2*4]         ; s1
        mov edx, eax
        ror edx, 17
        mov edi, eax
        ror edi, 19
        xor edx, edi
        shr eax, 10
        xor edx, eax
        add ecx, edx
        add ecx, [sha_w+bx-16*4]
        add ecx, [sha_w+bx-7*4]
        mov [sha_w+bx], ecx
        add bx, 4
        cmp bx, 256
        jb .w2
        ; V = H
        mov si, sha_h
        mov di, sha_v
        mov cx, 8
        rep movsd
        ; 64 rounds; V = a b c d e f g h at offsets 0,4,...,28
        xor bx, bx
.r:     mov eax, [sha_v+16]             ; e
        mov ecx, eax                    ; S1 = ror6 ^ ror11 ^ ror25
        ror ecx, 6
        mov edx, eax
        ror edx, 11
        xor ecx, edx
        ror edx, 14
        xor ecx, edx
        mov edx, eax                    ; ch = (e & f) ^ (~e & g)
        and edx, [sha_v+20]
        not eax
        and eax, [sha_v+24]
        xor edx, eax
        add ecx, edx
        add ecx, [sha_v+28]             ; + h
        add ecx, [sha_k+bx]
        add ecx, [sha_w+bx]
        mov ebp, ecx                    ; ebp = T1 (ecx is used by rep below)
        mov eax, [sha_v]                ; a
        mov edx, eax                    ; S0 = ror2 ^ ror13 ^ ror22
        ror edx, 2
        mov edi, eax
        ror edi, 13
        xor edx, edi
        ror edi, 9
        xor edx, edi
        mov edi, [sha_v+4]              ; b
        mov esi, eax
        and esi, edi                    ; a & b
        or eax, edi                     ; a | b
        and eax, [sha_v+8]              ; c & (a | b)
        or eax, esi                     ; maj
        add edx, eax                    ; edx = T2
        ; h=g g=f f=e e=d d=c c=b b=a  (move 7 dwords up by one)
        std
        mov si, sha_v+24
        mov di, sha_v+28
        mov cx, 7
        rep movsd
        cld
        add [sha_v+16], ebp             ; e = d + T1
        add ebp, edx
        mov [sha_v], ebp                ; a = T1 + T2
        add bx, 4
        cmp bx, 256
        jb .r
        ; H += V
        xor bx, bx
.h:     mov eax, [sha_v+bx]
        add [sha_h+bx], eax
        add bx, 4
        cmp bx, 32
        jb .h
        popad
        ret

        align 4
sha_h0: dd 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a
        dd 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
sha_k:  dd 0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5
        dd 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174
        dd 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da
        dd 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967
        dd 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85
        dd 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070
        dd 0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3
        dd 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2

sha_h   equ SHA_AREA
sha_v   equ SHA_AREA+32
sha_w   equ SHA_AREA+64          ; 256 bytes
sha_buf equ SHA_AREA+320         ; 128 bytes
SHA_AREA_SIZE equ 448
