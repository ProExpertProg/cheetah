//
// Created by Luka on 1/14/2021.
//

#include <stdio.h>
#include <stdint.h>
#include "cilk_abi_cilk_for.h"
#include "cilk2c_inlined.c"
#include "scheduler.h"
#include "readydeque.h"
#include "local.h"

#if INLINE_POP_LF
#define ATTR_POP_LF __always_inline
#else
#define ATTR_POP_LF __attribute_noinline__
#endif

ATTR_POP_LF __cilkrts_iteration_return __cilkrts_loop_frame_next(__cilkrts_inner_loop_frame *lf, __cilkrts_loop_frame *pLoopFrame) {
    __cilkrts_worker *w = get_worker_from_stack(&lf->sf);
//    cilkrts_alert(CFRAME,
//                    "(__cilkrts_loop_frame_next) attempting to obtain another iteration for frame %p",
//                    lf);
    CILK_ASSERT(CHECK_CILK_FRAME_MAGIC(w->g, &lf->sf));
    CILK_ASSERT(w == __cilkrts_get_tls_worker());
    CILK_ASSERT(&pLoopFrame->sf == lf->sf.fh->current_stack_frame);

    CILK_ASSERT(lf->sf.flags & CILK_FRAME_DETACHED);
    CILK_ASSERT(__cilkrts_is_inner_loop(&lf->sf));
    CILK_ASSERT(__cilkrts_is_loop(&pLoopFrame->sf));

    // THESE protocol

    CILK_ASSERT(lf->parentLF == pLoopFrame);

    // safe to read tail as we're the only ones updating it
    // either:
    // - we're at the boundary of the stack (we stole something nested and are now walking back up,
    //   with access to the loop frame as but not on our deque (not ever)
    // - the loop frame is on our deque, whether we have access to it or not
    CILK_ASSERT(w->tail == w->l->shadow_stack || *(w->tail - 1) == &pLoopFrame->sf);

    // we just need to make sure that the load of end happens after store of start
    uint64_t start = __atomic_load_n(&pLoopFrame->start, __ATOMIC_RELAXED);
    start++;
    __atomic_store_n(&pLoopFrame->start, start, __ATOMIC_SEQ_CST);

    // (B) start == end: we hold the last chunk; return SUCCESS_LAST_ITERATION without the lock, so that the caller does not
    // call us once more just to fail. Safe without the lock: end is only above its value when a thief's split fails,
    // which needs the thief to read start > its midpoint, impossible for a midpoint of start (start only grows).
    uint64_t end = __atomic_load_n(&pLoopFrame->end, __ATOMIC_SEQ_CST);
    if (__builtin_expect(start >= end, 0)) {
        if (start == end)
            return SUCCESS_LAST_ITERATION;
        ReadyDeque *deques = w->g->deques;
        worker_id self = w->self;
        deque_lock_self(deques, self);
        // no need for a fence because we now have exclusive access
        end = __atomic_load_n(&pLoopFrame->end, __ATOMIC_SEQ_CST);
        if (start > end) {
            pLoopFrame->start--;
            deque_unlock_self(deques, self);
            return FAIL_ITERATION;
        }
        deque_unlock_self(deques, self);
        // end can be back above start: a thief's failed split restores the end it had lowered tentatively
        if (start == end)
            return SUCCESS_LAST_ITERATION;
        // start < end: fall through to the common return. Every path that continues the loop then returns the constant
        // SUCCESS_ITERATION, so the caller's loop test folds into the start/end compare once this is inlined; a computed
        // status here leaves a test of the status register on the fast path.
    }

    // TODO perhaps the optimization if LF is left empty

    return SUCCESS_ITERATION;
}

/* Chunking policy "ceil" (lf-policy/ceil). We handle both types of loops with the same function.
 * - If exclusive, we execute [0, count) in chunks of [i, i + grainsize), always incrementing i by grainsize.
 * - If inclusive, we execute [0, count] in chunks of [i, i + grainsize - 1].
 * The loop frame covers ceil(iterations / grainsize) chunks, and the last chunk is clamped to count, so a count that is
 * not divisible by grainsize needs no separate remainder chunk (which the base policy runs in the continuation of a
 * spawned loop: the first thief of every loop then steals the tiny remainder instead of half the loop, plus a join).
 */

// Upper bound passed to body for the chunk starting at i: i + grainsize (exclusive) or i + grainsize - 1 (inclusive),
// clamped to count for the last chunk. Written as a comparison of count - i so that i + grainsize cannot overflow.
static inline __attribute__((always_inline)) uint64_t
chunk_hi64(uint64_t i, uint64_t count, unsigned int grainsize, int inclusive) {
    return count - i < grainsize - inclusive ? count : i + grainsize - inclusive;
}

static inline __attribute__((always_inline)) uint32_t
chunk_hi32(uint32_t i, uint32_t count, unsigned int grainsize, int inclusive) {
    return count - i < grainsize - inclusive ? count : i + grainsize - inclusive;
}

// we cannot inline this function because of local variables
static void __attribute__ ((noinline))
__cilkrts_cilk_loop_helper64(void *data, __cilk_abi_f64_t body, uint64_t count, unsigned int grainsize, int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    // We are entered after the setjmp in cilk_for_loop_*, so this is the loop frame
    // we are resumed in; it does not change while we run.
    __cilkrts_loop_frame *parent = (__cilkrts_loop_frame *)__cilkrts_current_fh->current_stack_frame;
    uint64_t i;
    __cilkrts_inner_loop_frame inner_lf;
    __cilkrts_enter_inner_loop_frame(&inner_lf, parent);

    __cilkrts_iteration_return status = __cilkrts_grab_first_iteration(&inner_lf, parent, &i);
    i *= grainsize;
    if (status == SUCCESS_ITERATION) {
        __cilkrts_detach(&inner_lf.sf, &parent->sf); // push the parent loop_frame to the deque

        do {
            CILK_ASSERT(i + grainsize == parent->start * grainsize);
            body(data, i, chunk_hi64(i, count, grainsize, inclusive));
            status = __cilkrts_loop_frame_next(&inner_lf, parent);
            i += grainsize;
        } while (status == SUCCESS_ITERATION);
    }

    if (status == SUCCESS_LAST_ITERATION) {
        body(data, i, chunk_hi64(i, count, grainsize, inclusive));
    }

    // local loop frame might have been modified if we have a nested loop inside loop body
    get_worker_from_stack(&inner_lf.sf)->local_loop_frame = parent;
    CILK_ASSERT(local_lf() == parent);

    // The inner loop frame is not a spawner, so if it was never detached there
    // is nothing to pop.
    if (inner_lf.sf.flags & CILK_FRAME_DETACHED)
        __cilk_helper_epilogue(&inner_lf.sf, &parent->sf, /* spawner */ false);
}

static void cilk_for_loop_64(__cilk_abi_f64_t body, void *data, uint64_t end, uint64_t count, unsigned int grain, int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    __cilkrts_loop_frame lf;
    __cilkrts_enter_loop_frame(&lf, 0, end);

    // cilk_for(int i = low; i < high; ++i) {

    // Contains the setjmp. We continue to the loop helper in both setjmp cases.
    __cilk_prepare_spawn(&lf.sf);

    __cilkrts_cilk_loop_helper64(data, body, count, grain, inclusive);

    CILK_ASSERT(local_lf()->start == local_lf()->end);

    // cannot use __cilkrts_sync because we cannot allow local_lf to be stored in a variable on the stack
    // maybe there's a way of doing that? still need setjmp in this function though
    if (!__cilkrts_synced(&local_lf()->sf)) {
        if (__builtin_setjmp(local_lf()->sf.ctx) == 0) {
            sysdep_save_fp_ctrl_state(&local_lf()->sf);
            __cilkrts_sync(&local_lf()->sf);
        } else {
            sanitizer_finish_switch_fiber();
        }
    }

    __cilkrts_leave_loop_frame(local_lf());
    // after the last frame we have left the cilkified region
    CILK_ASSERT(__cilkrts_need_to_cilkify || local_lf() == &lf);
}

static void cilk_for_impl_64(__cilk_abi_f64_t body, void *data, uint64_t count, unsigned int grain, int inclusive) {
    // count = q * grain + r with r < grain. The loop has count + inclusive iterations, hence
    // ceil((count + inclusive) / grain) = q + (r + inclusive > 0) chunks; computed this way because count + inclusive
    // overflows for an inclusive loop up to the maximum value.
    uint64_t q, r;

    if (grain == 1) {
        q = count;
        r = 0;
    } else if (((grain - 1) & grain) == 0) { // power of 2 grainsize
        q = count >> __builtin_ctz(grain); // trailing zeroes intrinsic
        r = count & (grain - 1);
    } else {
        q = count / grain, r = count % grain;
    }

    // sanity check
    CILK_ASSERT(q == count / grain);
    CILK_ASSERT(r == count % grain);

    cilk_for_loop_64(body, data, q + (r + inclusive > 0), count, grain, inclusive);
}

/**
 * 32-bit versions
 */

// we cannot inline this function because of local variables
static void __attribute__ ((noinline))
__cilkrts_cilk_loop_helper32(void *data, __cilk_abi_f32_t body, uint32_t count, unsigned int grainsize, int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    // We are entered after the setjmp in cilk_for_loop_*, so this is the loop frame
    // we are resumed in; it does not change while we run.
    __cilkrts_loop_frame *parent = (__cilkrts_loop_frame *)__cilkrts_current_fh->current_stack_frame;
    uint64_t i;
    __cilkrts_inner_loop_frame inner_lf;
    __cilkrts_enter_inner_loop_frame(&inner_lf, parent);

    __cilkrts_iteration_return status = __cilkrts_grab_first_iteration(&inner_lf, parent, &i);
    i *= grainsize;
    if (status == SUCCESS_ITERATION) {
        __cilkrts_detach(&inner_lf.sf, &parent->sf); // push the parent loop_frame to the deque

        do {
            CILK_ASSERT(i + grainsize == parent->start * grainsize);
            body(data, i, chunk_hi32(i, count, grainsize, inclusive));
            status = __cilkrts_loop_frame_next(&inner_lf, parent);
            i += grainsize;
        } while (status == SUCCESS_ITERATION);
    }

    if (status == SUCCESS_LAST_ITERATION) {
        body(data, i, chunk_hi32(i, count, grainsize, inclusive));
    }

    // local loop frame might have been modified if we have a nested loop inside loop body
    get_worker_from_stack(&inner_lf.sf)->local_loop_frame = parent;
    CILK_ASSERT(local_lf() == parent);

    // The inner loop frame is not a spawner, so if it was never detached there
    // is nothing to pop.
    if (inner_lf.sf.flags & CILK_FRAME_DETACHED)
        __cilk_helper_epilogue(&inner_lf.sf, &parent->sf, /* spawner */ false);
}

static void cilk_for_loop_32(__cilk_abi_f32_t body, void *data, uint32_t end, uint32_t count, unsigned int grain, int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    __cilkrts_loop_frame lf;
    __cilkrts_enter_loop_frame(&lf, 0, end);

    // cilk_for(int i = low; i < high; ++i) {

    // Contains the setjmp. We continue to the loop helper in both setjmp cases.
    __cilk_prepare_spawn(&lf.sf);

    __cilkrts_cilk_loop_helper32(data, body, count, grain, inclusive);

    CILK_ASSERT(local_lf()->start == local_lf()->end);

    // cannot use __cilkrts_sync because we cannot allow local_lf to be stored in a variable on the stack
    // maybe there's a way of doing that? still need setjmp in this function though
    if (!__cilkrts_synced(&local_lf()->sf)) {
        if (__builtin_setjmp(local_lf()->sf.ctx) == 0) {
            sysdep_save_fp_ctrl_state(&local_lf()->sf);
            __cilkrts_sync(&local_lf()->sf);
        } else {
            sanitizer_finish_switch_fiber();
        }
    }

    __cilkrts_leave_loop_frame(local_lf());
    // after the last frame we have left the cilkified region
    CILK_ASSERT(__cilkrts_need_to_cilkify || local_lf() == &lf);
}

static void cilk_for_impl_32(__cilk_abi_f32_t body, void *data, uint32_t count, unsigned int grain, int inclusive) {
    // count = q * grain + r with r < grain. The loop has count + inclusive iterations, hence
    // ceil((count + inclusive) / grain) = q + (r + inclusive > 0) chunks; computed this way because count + inclusive
    // overflows for an inclusive loop up to the maximum value.
    uint32_t q, r;

    if (grain == 1) {
        q = count;
        r = 0;
    } else if (((grain - 1) & grain) == 0) { // power of 2 grainsize
        q = count >> __builtin_ctz(grain); // trailing zeroes intrinsic
        r = count & (grain - 1);
    } else {
        q = count / grain, r = count % grain;
    }

    // sanity check
    CILK_ASSERT(q == count / grain);
    CILK_ASSERT(r == count % grain);

    cilk_for_loop_32(body, data, q + (r + inclusive > 0), count, grain, inclusive);
}
