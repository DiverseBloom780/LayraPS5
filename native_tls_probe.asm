; LayraPS5 - PS5 Emulator
; SPDX-License-Identifier: GPL-2.0-or-later

.code

PUBLIC LayraReadFsBase
LayraReadFsBase PROC
    db 0F3h, 048h, 00Fh, 0AEh, 0C0h ; RDFSBASE RAX
    ret
LayraReadFsBase ENDP

PUBLIC LayraReadGsBase
LayraReadGsBase PROC
    db 0F3h, 048h, 00Fh, 0AEh, 0C8h ; RDGSBASE RAX
    ret
LayraReadGsBase ENDP

PUBLIC LayraWriteFsBase
LayraWriteFsBase PROC
    mov rax, rcx
    db 0F3h, 048h, 00Fh, 0AEh, 0D0h ; WRFSBASE RAX
    ret
LayraWriteFsBase ENDP

; RCX=region, RDX=expected, R8=original-base output, R9=write value.
; No compiler-generated code executes while the temporary FS base is active.
PUBLIC LayraRunFsRelativeProbe
LayraRunFsRelativeProbe PROC
    push rbx
    mov r10, rcx
    mov r11, rdx
    db 0F3h, 048h, 00Fh, 0AEh, 0C0h ; RDFSBASE RAX
    mov qword ptr [r8], rax
    mov rbx, rax
    mov rax, r10
    db 0F3h, 048h, 00Fh, 0AEh, 0D0h ; WRFSBASE RAX
    mov rax, qword ptr fs:[0]
    cmp rax, r11
    jne probe_failed
    mov qword ptr fs:[8], r9
    mov rax, qword ptr fs:[8]
    cmp rax, r9
    jne probe_failed
    mov r10d, 1
    jmp probe_restore
probe_failed:
    xor r10d, r10d
probe_restore:
    mov rax, rbx
    db 0F3h, 048h, 00Fh, 0AEh, 0D0h ; WRFSBASE RAX
    mov eax, r10d
    pop rbx
    ret
LayraRunFsRelativeProbe ENDP

END
