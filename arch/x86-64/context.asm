; arch/x86-64/context.asm - kernel thread context switch
;
; Cooperative frame layout (must match threads/threads.c init stack):
;   [rsp+0]  return address (thread_start on a fresh thread)
;   push order on a live thread: rbp, rbx, r12, r13, r14, r15
;
; switch_ctx(rdi = &old_tcb->ksp | NULL, rsi = new_tcb->ksp):
;   push callee-saved registers, store the new stack pointer into the old
;   TCB, load the next TCB stack pointer and pop its registers.
;   rdi == NULL is legal (APs joining the scheduler have no TCB to save):
;   the save is skipped and the AP's park stack is simply abandoned.

bits 64
section .text

global switch_ctx
global thread_start

switch_ctx:
    push rbp
    push rbx
    push r12
    push r13
    push r14
    push r15

    test rdi, rdi
    jz .nosave
    mov [rdi], rsp               ; save current kernel stack pointer
.nosave:
    mov rsp, rsi                 ; switch to the next thread's stack

    pop r15
    pop r14
    pop r13
    pop r12
    pop rbx
    pop rbp
    ret                          ; into thread_start for new threads

; user_iret_trampoline: the first resume of a ring-3 task "returns" here
; from switch_ctx. Releases the inherited run-queue lock (schedule()
; holds it across switch_ctx), arms TSS.rsp0 for this task, then iretq
; enters user mode with the frame thread_create_user built.
global user_iret_trampoline
extern user_ring3_bootstrap_c
user_iret_trampoline:
    call user_ring3_bootstrap_c
    iretq

; user_iret_full_trampoline: first resume of a FORKED ring-3 child.
; switch_ctx already restored the callee-saved set (r15..rbp); this
; stub then restores the volatile GPRs the fork frame carries
; (rax first: 0 = "I am the child"), runs the usual bootstrap, and
; iretq continues the parent's syscall return path in the child.
global user_iret_full_trampoline
user_iret_full_trampoline:
    call user_ring3_bootstrap_c        ; may clobber volatile regs
    pop rax
    pop rdi
    pop rsi
    pop rdx
    pop rcx
    pop r8
    pop r9
    pop r10
    pop r11
    iretq

; thread_start: entry point executed by every newly created thread.
; Called by scheduler via switch_ctx when the fresh context runs for the
; first time; the C side supplies the thread function through the TCB.
global thread_entry_trampoline
extern thread_entry_trampoline_c

thread_start:
    call thread_entry_trampoline_c   ; never returns for normal threads
.halt:
    cli
    hlt
    jmp .halt
