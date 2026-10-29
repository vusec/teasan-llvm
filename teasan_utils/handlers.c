/*
  TeaSan handlers
*/

#include <stdalign.h>
#include <stdbool.h>
#include <stdint.h>

#define SH_INLINE __attribute__((always_inline))

static volatile alignas(64) uint8_t one[64] = {1};

/* == teasan_handler_extend_clflush == */

SH_INLINE
bool teasan_handler_extend_clflush(bool condition) {
  asm volatile(
    "clflush (%[one]);\n"
    "and (%[one]), %[cond];\n"
    : [cond] "+r" (condition)
    : [one] "r" (&one)
    : "cc"
  );

  return condition;
}

/* -- teasan_handler_extend_clflush -- */


/* == teasan_handler_extend_lockxchg == */

SH_INLINE
bool teasan_handler_extend_lockxchg(bool condition) {
  register uint8_t another_one = 1;

  asm volatile(
    "lock xchg %[one], %[another_one];\n"
    "and %[another_one], %[cond];\n"
    : [cond] "+r" (condition), [another_one] "+r" (another_one), [one] "+m" (one)
    :
    : "cc"
  );

  return condition && another_one;
}

/* -- teasan_handler_extend_lockxchg -- */


/* == teasan_handler_divert_smc == */

// Switches for different versions of the SMC divert handler
#define DIVERT_SMC_SIMPLE_GADGETS 0
#define DIVERT_SMC_NESTED_MISPREDICTIONS 1
#define DIVERT_SMC_CACHE_SET_ID "60"

// Define divert handler section and align it to 4k page boundary
__asm__ (
  ".section .teasan_handler_divert_smc_section, \"awx\"\n\t"
  ".p2align 12, 0x90\n\t"

  // Align to specific cache set
  ".rep 64 * " DIVERT_SMC_CACHE_SET_ID "\n\t"
  "nop\n\t"
  ".endr\n\t"
);

// Counter for smc trickery (NOT in the same cacheline as the function)
static volatile alignas(64) uint8_t ctr = 0;

__attribute__((aligned(64), section(".teasan_handler_divert_smc_section")))
bool teasan_handler_divert_smc(bool condition) {
  // Prepare & mark registers
  register uint8_t ctr_inc asm("al");
  register uint8_t ctr_tmp asm("bl");
  register uint8_t cnd_out asm("cl");

  // Update counter
  ctr_inc = (uint8_t) (1);
  ctr_tmp = (uint8_t) (ctr + ctr_inc);
  ctr = ctr_tmp;

#if DIVERT_SMC_SIMPLE_GADGETS == 1
  // Fence to block nested speculation
  asm volatile("sfence");
#endif

  asm volatile (
    // Patch following instruction with new immediate by overwriting imm8
    "lock addb %[ctr_inc], 1f+1(%%rip)\n\t"

    // Load '0' (will be overwritten)
    "1:\n\t"
    "movb $0, %[cnd_out]\n\t"

    : [cnd_out] "=r" (cnd_out)
    : [ctr_inc] "r" (ctr_inc)
    : "memory"
  );

  // Compute whether we are in speculation and from this the new condition
#if DIVERT_SMC_NESTED_MISPREDICTIONS == 1
  bool is_spec = (bool) (cnd_out ^ ctr_tmp);
#else
  bool is_spec = (bool) ((cnd_out + 1) == ctr_tmp);
#endif
  return condition ^ is_spec;
}

/* -- teasan_handler_divert_smc -- */


// Continue normal text section
__asm__ (
  ".section .text\n\t"
);

#if 1
#include <stdbool.h>

#if !defined(__x86_64__)
#  error "divert_rsb: this implementation is x86-64 only"
#endif

#ifndef __has_attribute
#  define __has_attribute(x) 0
#endif

#define DIVERT_RSB_STR2(x) #x
#define DIVERT_RSB_STR(x)  DIVERT_RSB_STR2(x)

/*
 * Rewrite modes for the architectural helper return address.
 *
 * The helper call naturally returns to a 2-byte wrong-path gadget:
 *
 *     .byte 0x34, 0x01        // xorb $1, %al
 *
 * Architecturally, the helper rewrites its return address to skip that gadget.
 * Microarchitecturally, the RSB prediction still points at the gadget.
 */
#define DIVERT_RSB_REWRITE_ADDQ       0
#define DIVERT_RSB_REWRITE_ADDL       1
#define DIVERT_RSB_REWRITE_LOCK_ADDB  2
#define DIVERT_RSB_REWRITE_LOCK_ADDL  3
#define DIVERT_RSB_REWRITE_LOCK_ADDQ  4

#ifndef DIVERT_RSB_REWRITE_MODE
#  define DIVERT_RSB_REWRITE_MODE DIVERT_RSB_REWRITE_LOCK_ADDQ
#endif

#ifndef DIVERT_RSB_SCRATCH_BYTES
#  define DIVERT_RSB_SCRATCH_BYTES 256
#endif

/*
 * Optional:
 *
 *   -DDIVERT_RSB_PRIVATE_RET_SLOT
 *
 * Move the helper's return-address slot away from the caller's normal stack
 * line. This is mainly useful when combining with DIVERT_RSB_CLFLUSH_RET_SLOT:
 * the flushed line is then a private scratch line, not the caller's actual
 * return-address / nearby stack-data line.
 */
#ifdef DIVERT_RSB_PRIVATE_RET_SLOT

#  if DIVERT_RSB_SCRATCH_BYTES < 192
#    error "DIVERT_RSB_SCRATCH_BYTES should be at least 192"
#  endif

#  if DIVERT_RSB_SCRATCH_BYTES > 65535
#    error "DIVERT_RSB_SCRATCH_BYTES must fit RET imm16"
#  endif

#  if (DIVERT_RSB_SCRATCH_BYTES & 15) != 0
#    error "DIVERT_RSB_SCRATCH_BYTES should be 16-byte aligned"
#  endif

#  define DIVERT_RSB_WRAPPER_SCRATCH                                      \
    "subq   $" DIVERT_RSB_STR(DIVERT_RSB_SCRATCH_BYTES) ", %%rsp\n\t"

#  define DIVERT_RSB_INNER_RET                                             \
    "retq   $" DIVERT_RSB_STR(DIVERT_RSB_SCRATCH_BYTES) "\n\t"

#else

#  define DIVERT_RSB_WRAPPER_SCRATCH ""
#  define DIVERT_RSB_INNER_RET       "retq\n\t"

#endif

/*
 * Return-address rewrite.
 *
 * ADDQ:
 *   Smallest robust default.
 *
 * ADDL:
 *   Same instruction count as ADDQ, but only updates the low 32 bits of the
 *   64-bit return-address slot. The following RET does an 8-byte load, so this
 *   is a cheap store-forwarding-stress experiment. Architecturally safe unless
 *   the 2-byte skip crosses a 4 GiB low-address wrap boundary.
 *
 * LOCK ADDQ:
 *   Slow locked RMW rewrite. Useful as an alternative / addition to CLFLUSH
 *   when benchmarking transient-window size.
 */
#if DIVERT_RSB_REWRITE_MODE == DIVERT_RSB_REWRITE_ADDQ
#  define DIVERT_RSB_REWRITE_RA \
    "addq   $2, (%rsp)\n\t"

#elif DIVERT_RSB_REWRITE_MODE == DIVERT_RSB_REWRITE_ADDL
#  define DIVERT_RSB_REWRITE_RA \
    "addl   $2, (%rsp)\n\t"

#elif DIVERT_RSB_REWRITE_MODE == DIVERT_RSB_REWRITE_LOCK_ADDB
#  define DIVERT_RSB_REWRITE_RA \
    "lock addb $2, (%rsp)\n\t"

#elif DIVERT_RSB_REWRITE_MODE == DIVERT_RSB_REWRITE_LOCK_ADDL
#  define DIVERT_RSB_REWRITE_RA \
    "lock addl $2, (%rsp)\n\t"

#elif DIVERT_RSB_REWRITE_MODE == DIVERT_RSB_REWRITE_LOCK_ADDQ
#  define DIVERT_RSB_REWRITE_RA \
    "lock addq $2, (%rsp)\n\t"

#else
#  error "bad DIVERT_RSB_REWRITE_MODE"
#endif

/*
 * Optional:
 *
 *   -DDIVERT_RSB_CLFLUSH_RET_SLOT
 *
 * Flush the cache line containing the return-address slot consumed by the
 * helper's final RET. With DIVERT_RSB_PRIVATE_RET_SLOT, this is a scratch line.
 */
#ifdef DIVERT_RSB_CLFLUSH_RET_SLOT
#  define DIVERT_RSB_CLFLUSH \
    "clflush (%rsp)\n\t"
#else
#  define DIVERT_RSB_CLFLUSH ""
#endif

#if __has_attribute(no_stack_protector)
#  define DIVERT_RSB_NOSP __attribute__((no_stack_protector))
#else
#  define DIVERT_RSB_NOSP
#endif

/*
 * Helper.
 *
 * Entry:
 *   %dil   = cond
 *   (%rsp) = return address pushed by the wrapper's call
 *
 * The wrapper's call return address points at the wrong-path-only xor gadget.
 * We rewrite it to skip that gadget architecturally, optionally delay the RET,
 * then return.
 */
//__attribute__((naked, noinline, used, no_instrument_function))
__attribute__((naked,noinline))
bool divert_rsb_inner(bool cond)
{
    __asm__ volatile(
        "movzbl %dil, %eax\n\t"

        DIVERT_RSB_REWRITE_RA
        DIVERT_RSB_CLFLUSH

        DIVERT_RSB_INNER_RET
    );
}

/*
 * Public wrapper.
 *
 * Architecturally returns cond.
 * Microarchitecturally, the helper's RET is predicted to the xor gadget below,
 * so the transient continuation sees !cond.
 */
__attribute__((aligned(64), section(".teasan_handler_divert_rsb_section")))
bool teasan_handler_divert_rsb(bool cond)
{
    bool out;

    __asm__ volatile(
        /*
         * Optional private scratch return slot.
         */
        DIVERT_RSB_WRAPPER_SCRATCH

        /*
         * This call pushes the address of the next instruction into both:
         *
         *   architectural stack return slot
         *   RSB prediction stack
         *
         * The helper rewrites only the architectural stack copy.
         */
        "call   divert_rsb_inner\n\t"

        /*
         * Wrong-path-only gadget.
         *
         *   34 01 = xorb $1, %al
         *
         * Architectural return address is rewritten to skip this.
         * RSB-predicted return still lands here.
         */
        ".byte  0x34, 0x01\n\t"

        /*
         * Real architectural continuation.
         * Wrong-path execution falls through here after flipping %al.
         */
        "1:\n\t"

        : "=a" (out)
        : "D" (cond)
        : "cc", "memory"
    );

    return out;
}

#undef DIVERT_RSB_CLFLUSH
#undef DIVERT_RSB_REWRITE_RA
#undef DIVERT_RSB_INNER_RET
#undef DIVERT_RSB_WRAPPER_SCRATCH
#undef DIVERT_RSB_STR
#undef DIVERT_RSB_STR2
#endif
