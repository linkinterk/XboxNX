# v0.20.37: un programa que lanza y atrapa como lo hace el compilador del Xbox.
# tools/excepciones.py lo pasa a tests/excepciones_prueba.h.
# v0.20.38: el que atrapa hace lo mismo que la biblioteca de C++ de Microsoft:
# vuelve a enganchar el registro que había (el del sistema) y lo quita al salir.
# esi = tabla: [0] RtlRaiseException [4] RtlUnwind [0x40] EXCEPTION_RECORD [0x90] texto
.intel_syntax noprefix
.code32
    call 1f
1:  pop edi
.macro pone, quien
    push esi
    lea eax, [edi + \quien - 1b]
    push eax
    push dword ptr fs:[0]
    mov fs:[0], esp
.endm
.macro quita
    pop dword ptr fs:[0]
    add esp, 8
.endm
.macro sigue, donde
    lea eax, [edi + \donde - 1b]
    mov [esi + 0x9C], eax
.endm
    mov ebp, 0x5AFE0000
    mov [esi + 0x3C], esp
# 1) lanza; el de adentro no es, el de afuera lo atrapa
    pone atrapa
    mov [esi + 8], esp
    pone pasa
    pone pasa
    lea eax, [esi + 0x40]
    mov dword ptr [eax], 0xE06D7363
    mov dword ptr [eax + 4], 1
    mov dword ptr [eax + 0x10], 3
    mov dword ptr [eax + 0x14], 0x19930520
    lea ecx, [esi + 0x90]
    mov [eax + 0x18], ecx
    sigue atrapado
    lea eax, [esi + 0x40]
    push eax
    call [esi]
    mov dword ptr [esi + 0x10], 0xBAD
    hlt
atrapado:                       # esp = el registro de afuera
    mov [esi + 0x30], ebp
    quita
# 1b) la misma función lanza y atrapa, dos veces (Unreal se quedaba dando vueltas)
    mov dword ptr [esi + 0x38], 2
veces:
    pone atrapa
    sigue otra
    lea eax, [esi + 0x40]
    push eax
    call [esi]
    hlt
otra:
    quita
    dec dword ptr [esi + 0x38]
    jnz veces
# 1c) un manejador que lanza otro error mientras le preguntan
    pone atrapa
    pone anida
    sigue anidado
    lea eax, [esi + 0x40]
    push eax
    call [esi]
    hlt
anidado:
    quita
# 2) sin recuerdo de la 1: uno que arregla y dice "sigue donde estabas"
    pone arregla
    mov dword ptr [esi + 0x44], 0
    mov ebx, esp
    lea eax, [esi + 0x40]
    push eax
    call [esi]
    sub ebx, esp
    mov [esi + 0x28], ebx
    mov [esi + 0x2C], eax
    quita
# 3) RtlUnwind sin EXCEPTION_RECORD (un salto que sale de dos funciones)
    pone atrapa
    mov ebx, esp
    pone pasa
    pone pasa
    push 0x4321
    push 0
    push 0
    push ebx
    call [esi + 4]
    mov [esi + 0x34], eax
    mov eax, fs:[0]
    sub eax, ebx
    mov [esi + 0x38], eax
    mov esp, ebx
    quita
    sub [esi + 0x3C], esp
# 4) nadie lo atrapa
    pone pasa
    mov dword ptr [esi + 0x44], 1
    lea eax, [esi + 0x40]
    push eax
    call [esi]
    mov dword ptr [esi + 0x10], 0xBAD2
    hlt

pasa:                           # (rec, registro, contexto, disp)
    mov eax, [esp + 4]
    mov ecx, [esp + 8]
    mov ecx, [ecx + 8]
    test dword ptr [eax + 4], 6
    jz 2f
    inc dword ptr [ecx + 0x14]
    jmp 3f
2:  inc dword ptr [ecx + 0x18]
3:  mov ebx, 0xDEAD             # el de verdad los conserva; aquí, por si no
    mov esi, 0xDEAD
    mov edi, 0xDEAD
    mov eax, 1
    ret
atrapa:
    mov eax, [esp + 4]
    mov ebx, [esp + 8]
    mov esi, [ebx + 8]
    test dword ptr [eax + 4], 6
    jnz 2f
    call 3f
3:  pop edi
    sub edi, 3b - 1b
    mov ecx, [eax + 4]
    mov [esi + 0x98], ecx       # 0x10 ya no
    push dword ptr fs:[0]
    push 0x1234
    push eax
    push 0
    push ebx
    call [esi + 4]
    mov [esi + 0x20], eax
    mov eax, fs:[0]
    mov [esi + 0x24], eax
    pop ecx                     # el del sistema, otra vez delante
    mov edx, [esp + 4]
    and dword ptr [edx + 4], ~2
    mov [ecx], eax
    mov fs:[0], ecx
    mov ecx, fs:[0]             # aquí iría el catch; al salir, se quita
    mov ecx, [ecx]
    mov fs:[0], ecx
    mov ebp, 0x5AFE0000         # el compilador lo saca del registro
    mov esp, ebx
    jmp [esi + 0x9C]
2:  inc dword ptr [esi + 0x1C]
    mov eax, 1
    ret
anida:
    mov eax, [esp + 4]
    mov ecx, [esp + 8]
    mov ecx, [ecx + 8]
    test dword ptr [eax + 4], 6
    jnz 3f
    test dword ptr [eax + 4], 0x10
    jnz 2f
    lea eax, [ecx + 0x68]
    mov dword ptr [eax], 0xE06D7363
    mov dword ptr [eax + 4], 1
    mov dword ptr [eax + 0x10], 0
    push eax
    call [ecx]
    hlt
2:  inc dword ptr [ecx + 0x94]
3:  mov eax, 1
    ret
arregla:
    mov eax, [esp + 0xC]
    mov dword ptr [eax + 0x21C], 0x777
    xor eax, eax
    ret
