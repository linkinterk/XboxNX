# XboxNX v0.20.37: RtlRaiseException y RtlUnwind, en x86 (corren en la CPU del
# juego: llaman a los manejadores del juego, que muchas veces no vuelven).
# tools/excepciones.py lo pasa a source/excepciones.h.
#
# Cada función del juego que atrapa errores deja en su pila un registro
# {anterior, manejador}; fs:[0] apunta al último. Lanzar es preguntarle a cada
# uno, del último al primero (0: sigue donde estaba, 1: no es mío). El que lo
# atrapa llama a RtlUnwind, que les avisa a los de en medio (para que limpien) y
# los quita, y luego salta él mismo a su código.
#
# v0.20.38: mientras corre un manejador, el sistema también tiene su registro en
# la cadena (como ExecuteHandler en Windows). La biblioteca de C++ de Microsoft
# cuenta con él: después de deshacer, lo vuelve a enganchar delante del que
# atrapó, y al salir del catch lo quita. Sin él enganchaba el del juego consigo
# mismo, y la vez siguiente la cadena no terminaba nunca (Unreal Championship 2).
.intel_syntax noprefix
.code32
.equ CTX, 0x238                 # CONTEXT del Xbox: 0x208 edi ... 0x234 ss
.equ C, -16 - CTX               # desde ebp
.equ REC, C - 0x50              # un EXCEPTION_RECORD propio (RtlUnwind sin uno)

lanza:                          # RtlRaiseException(rec)
    push ebp
    mov ebp, esp
    pushfd
    push 0                      # [ebp-8]: lo que deja el manejador
    push 0                      # [ebp-12]: el registro en curso
    push 0                      # [ebp-16]: hasta dónde es un error dentro de otro
    lea esp, [ebp + REC]
    call contexto
    lea eax, [ebp + 0xC]
    mov [edi + 0x230], eax      # la pila al volver
    mov esi, [ebp + 8]
    mov eax, [ebp + 4]
    mov [esi + 0xC], eax        # ExceptionAddress
    mov ebx, fs:[0]
1:  call sirve
    jz nadie
    call 5f
5:  pop edx
    add edx, offset en_lanza - 5b
    mov eax, esi
    call pregunta
    mov esi, [ebp + 8]
    cmp ebx, [ebp - 16]         # ya se pasó del error de afuera
    jne 3f
    and dword ptr [esi + 4], ~0x10
    mov dword ptr [ebp - 16], 0
3:  test eax, eax
    jz 2f
    cmp eax, 2                  # ExceptionNestedException
    jne 4f
    or dword ptr [esi + 4], 0x10 # EXCEPTION_NESTED_CALL
    mov eax, [ebp - 8]
    cmp eax, [ebp - 16]
    jbe 4f
    mov [ebp - 16], eax
4:  mov ebx, [ebx]
    jmp 1b
2:  test dword ptr [esi + 4], 1 # no se podía seguir
    jnz nadie
    jmp vuelve

.balign 16
deshace:                        # RtlUnwind(registro, ip, rec, valor)
    push ebp
    mov ebp, esp
    pushfd
    push 0
    push 0
    push 0
    lea esp, [ebp + REC]
    call contexto
    lea eax, [ebp + 0x18]
    mov [edi + 0x230], eax
    mov eax, [ebp + 0x14]
    mov [edi + 0x21C], eax
    mov esi, [ebp + 0x10]
    test esi, esi
    jnz 1f
    lea esi, [ebp + REC]
    mov [ebp + 0x10], esi
    mov dword ptr [esi], 0xC0000027 # STATUS_UNWIND
    xor eax, eax
    mov [esi + 4], eax
    mov [esi + 8], eax
    mov [esi + 0x10], eax
    mov eax, [ebp + 4]
    mov [esi + 0xC], eax
1:  or dword ptr [esi + 4], 2   # EXCEPTION_UNWINDING
    cmp dword ptr [ebp + 8], 0
    jne 2f
    or dword ptr [esi + 4], 4   # EXCEPTION_EXIT_UNWIND
2:  mov ebx, fs:[0]
3:  cmp ebx, [ebp + 8]
    je vuelve
    call sirve
    jz nadie
    call 5f
5:  pop edx
    add edx, offset en_deshace - 5b
    mov eax, esi
    call pregunta
    mov esi, [ebp + 0x10]
    cmp eax, 3                  # ExceptionCollidedUnwind
    jne 4f
    mov ebx, [ebp - 8]
4:  mov ebx, [ebx]
    mov fs:[0], ebx
    jmp 3b

# los registros a CONTEXT (edi)
contexto:
    mov [ebp + C + 0x21C], eax
    mov [ebp + C + 0x218], ecx
    mov [ebp + C + 0x214], edx
    mov [ebp + C + 0x210], ebx
    mov [ebp + C + 0x20C], esi
    mov [ebp + C + 0x208], edi
    lea edi, [ebp + C]
    mov dword ptr [edi], 0x10007
    mov eax, [ebp]
    mov [edi + 0x220], eax
    mov eax, [ebp + 4]
    mov [edi + 0x224], eax
    mov dword ptr [edi + 0x228], 8
    mov eax, [ebp - 4]
    mov [edi + 0x22C], eax
    mov dword ptr [edi + 0x234], 0x10
    cld
    ret

# ZF: ebx no es un registro (se acabaron, o no está más arriba en la pila)
sirve:
    cmp ebx, -1
    je 1f
    test bl, 3
    jnz 2f
    cmp ebx, ebp
    ja 1f
2:  xor eax, eax
1:  ret

# eax = manejador(rec eax, registro ebx, contexto, &[ebp-8]), con nuestro
# registro {anterior, edx, ebx} al frente de la cadena
pregunta:
    mov [ebp - 12], ebx
    push ebx
    push edx
    push dword ptr fs:[0]
    mov fs:[0], esp
    lea ecx, [ebp - 8]
    push ecx
    push edi
    push ebx
    push eax
    call [ebx + 4]
    mov ecx, [ebp + REC - 16]   # el que había
    mov fs:[0], ecx
    mov ebx, [ebp - 12]
    lea edi, [ebp + C]
    mov ecx, [ebp + REC - 4]    # la vuelta de esta función
    lea esp, [ebp + REC]
    jmp ecx

# nuestro manejador (rec, registro, contexto, disp): un error que sale de un
# manejador mientras se preguntaba (2) o se deshacía (3); si no, 1: no es mío
en_lanza:
    mov ecx, [esp + 4]
    mov eax, 1
    test dword ptr [ecx + 4], 6
    jnz 1f
    mov al, 2
    jmp 2f
en_deshace:
    mov ecx, [esp + 4]
    mov eax, 1
    test dword ptr [ecx + 4], 6
    jz 1f
    mov al, 3
2:  mov ecx, [esp + 8]
    mov ecx, [ecx + 8]
    mov edx, [esp + 0x10]
    mov [edx], ecx
1:  ret

# NtContinue(edi)
vuelve:
    mov edx, [edi + 0x230]
    sub edx, 8
    mov eax, [edi + 0x224]
    mov [edx + 4], eax
    mov eax, [edi + 0x22C]
    mov [edx], eax
    mov eax, [edi + 0x21C]
    mov ecx, [edi + 0x218]
    mov ebx, [edi + 0x210]
    mov esi, [edi + 0x20C]
    mov ebp, [edi + 0x220]
    mov esp, edx
    mov edx, [edi + 0x214]
    mov edi, [edi + 0x208]
    popfd
    ret

# nadie lo atrapó: que lo diga runner.c (int 0x3F, 0x3FB; esi = rec)
nadie:
    .byte 0xCD, 0x3F, 0xFB, 0x03
    hlt
