/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Native stack switches for Android/AArch64. QEMU may resume a coroutine on
 * a different thread, including when recycling one through the shared pool.
 * Bionic's sigjmp_buf does not support that. On PAC-enabled Android builds
 * restoring one on another thread can fault in longjmp.
 */
#include "qemu/osdep.h"
#include "qemu/coroutine_int.h"
#include "qemu/coroutine-tls.h"

typedef struct {
    uint64_t x19_x30[12];
    uint64_t sp;
    uint64_t d8_d15[8];
} CoroutineRegisters;

G_STATIC_ASSERT(offsetof(CoroutineRegisters, sp) == 96);
G_STATIC_ASSERT(offsetof(CoroutineRegisters, d8_d15) == 104);

typedef struct {
    Coroutine base;
    CoroutineRegisters registers;
    void *stack;
    size_t stack_size;
} CoroutineAarch64;

QEMU_DEFINE_STATIC_CO_TLS(Coroutine *, current);
QEMU_DEFINE_STATIC_CO_TLS(CoroutineAarch64, leader);

CoroutineAction coroutine_aarch64_swap(CoroutineRegisters *from,
                                       const CoroutineRegisters *to,
                                       CoroutineAction action);
void coroutine_aarch64_start(void);

/*
 * This is an AAPCS64 call boundary. Save SP, LR and the callee-saved integer
 * and FP registers. x18 and thread-local state stay with the current thread.
 * LR is the ordinary return address from BL, with no thread-specific PAC.
 * A fresh stack starts in the trampoline with the Coroutine in x19.
 * No unwind frame can describe the change to another stack.
 */
__asm__(
    ".text\n"
    ".p2align 2\n"
    ".globl coroutine_aarch64_swap\n"
    ".hidden coroutine_aarch64_swap\n"
    ".type coroutine_aarch64_swap, %function\n"
    "coroutine_aarch64_swap:\n"
    "    hint #34\n"                    /* BTI c (NOP on older cores) */
    "    stp x19, x20, [x0, #0]\n"
    "    stp x21, x22, [x0, #16]\n"
    "    stp x23, x24, [x0, #32]\n"
    "    stp x25, x26, [x0, #48]\n"
    "    stp x27, x28, [x0, #64]\n"
    "    stp x29, x30, [x0, #80]\n"
    "    mov x3, sp\n"
    "    str x3, [x0, #96]\n"
    "    stp d8, d9, [x0, #104]\n"
    "    stp d10, d11, [x0, #120]\n"
    "    stp d12, d13, [x0, #136]\n"
    "    stp d14, d15, [x0, #152]\n"
    "    ldp d8, d9, [x1, #104]\n"
    "    ldp d10, d11, [x1, #120]\n"
    "    ldp d12, d13, [x1, #136]\n"
    "    ldp d14, d15, [x1, #152]\n"
    "    ldp x19, x20, [x1, #0]\n"
    "    ldp x21, x22, [x1, #16]\n"
    "    ldp x23, x24, [x1, #32]\n"
    "    ldp x25, x26, [x1, #48]\n"
    "    ldp x27, x28, [x1, #64]\n"
    "    ldp x29, x30, [x1, #80]\n"
    "    ldr x3, [x1, #96]\n"
    "    mov sp, x3\n"
    "    mov w0, w2\n"
    "    ret\n"
    ".size coroutine_aarch64_swap, .-coroutine_aarch64_swap\n"
    ".p2align 2\n"
    ".globl coroutine_aarch64_start\n"
    ".hidden coroutine_aarch64_start\n"
    ".type coroutine_aarch64_start, %function\n"
    "coroutine_aarch64_start:\n"
    "    hint #34\n"
    "    mov x0, x19\n"
    "    mov x30, xzr\n"                /* End of the new stack's call chain */
    "    b coroutine_aarch64_run\n"
    ".size coroutine_aarch64_start, .-coroutine_aarch64_start\n"
);

static void __attribute__((used, noreturn)) coroutine_aarch64_run(Coroutine *co)
{
    for (;;) {
        co->entry(co->entry_arg);
        qemu_coroutine_switch(co, co->caller, COROUTINE_TERMINATE);
    }
}

Coroutine *qemu_coroutine_new(void)
{
    CoroutineAarch64 *co = g_new0(CoroutineAarch64, 1);

    co->stack_size = COROUTINE_STACK_SIZE;
    co->stack = qemu_alloc_stack(&co->stack_size);
    co->registers.sp = ((uintptr_t)co->stack + co->stack_size) & ~(uintptr_t)15;
    co->registers.x19_x30[0] = (uintptr_t)&co->base;
    co->registers.x19_x30[11] = (uintptr_t)coroutine_aarch64_start;
    return &co->base;
}

void qemu_coroutine_delete(Coroutine *co_)
{
    CoroutineAarch64 *co = DO_UPCAST(CoroutineAarch64, base, co_);

    qemu_free_stack(co->stack, co->stack_size);
    g_free(co);
}

CoroutineAction qemu_coroutine_switch(Coroutine *from_, Coroutine *to_,
                                     CoroutineAction action)
{
    CoroutineAarch64 *from = DO_UPCAST(CoroutineAarch64, base, from_);
    CoroutineAarch64 *to = DO_UPCAST(CoroutineAarch64, base, to_);

    set_current(to_);
    return coroutine_aarch64_swap(&from->registers, &to->registers, action);
}

Coroutine *qemu_coroutine_self(void)
{
    Coroutine *co = get_current();

    if (!co) {
        co = &get_ptr_leader()->base;
        set_current(co);
    }
    return co;
}

bool qemu_in_coroutine(void)
{
    Coroutine *co = get_current();

    return co && co->caller;
}
