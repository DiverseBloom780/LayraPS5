; LayraPS5 - PS5 Emulator
; SPDX-License-Identifier: GPL-2.0-or-later

OPTION CASEMAP:NONE
EXTERN RunGuestDispatchProbe:PROC

.code
LayraHostRegisterProbe PROC
    push rbx
    push rbp
    push rsi
    push rdi
    push r12
    push r13
    push r14
    push r15
    sub rsp, 28h

    mov rbx, 11111111h
    mov rbp, 22222222h
    mov rsi, 33333333h
    mov rdi, 44444444h
    mov r12, 55555555h
    mov r13, 66666666h
    mov r14, 77777777h
    mov r15, 18888888h
    call RunGuestDispatchProbe

    xor eax, eax
    cmp rbx, 11111111h
    jne probe_rbp
    or eax, 1
probe_rbp:
    cmp rbp, 22222222h
    jne probe_rsi
    or eax, 2
probe_rsi:
    cmp rsi, 33333333h
    jne probe_rdi
    or eax, 4
probe_rdi:
    cmp rdi, 44444444h
    jne probe_r12
    or eax, 8
probe_r12:
    cmp r12, 55555555h
    jne probe_r13
    or eax, 10h
probe_r13:
    cmp r13, 66666666h
    jne probe_r14
    or eax, 20h
probe_r14:
    cmp r14, 77777777h
    jne probe_r15
    or eax, 40h
probe_r15:
    cmp r15, 18888888h
    jne probe_done
    or eax, 80h
probe_done:
    add rsp, 28h
    pop r15
    pop r14
    pop r13
    pop r12
    pop rdi
    pop rsi
    pop rbp
    pop rbx
    ret
LayraHostRegisterProbe ENDP
END
