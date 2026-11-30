/* arch/x86-64/context.h - thread context switch primitives */
#ifndef TAVRIX_ARCH_CONTEXT_H
#define TAVRIX_ARCH_CONTEXT_H

#include <stdint.h>

/* push callee-saved regs, store rsp into *old_ksp, load new_ksp, pop
 * callee-saved regs, re-enable interrupts (sti) and ret */
void switch_ctx(uint64_t *old_ksp, uint64_t new_ksp);

/* entry point executed by every fresh thread (defined in context.asm,
 * forwards into threads.c) */
void thread_start(void);

/* ring-3 first-resume path: finish_switch() then iretq into CPL 3 */
void user_iret_trampoline(void);

/* fork-child first-resume path: finish_switch(), restore the volatile
 * GPRs carried below the frame (rax first = 0), then iretq */
void user_iret_full_trampoline(void);

#endif /* TAVRIX_ARCH_CONTEXT_H */
