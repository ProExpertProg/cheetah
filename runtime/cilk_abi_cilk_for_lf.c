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

    if (__builtin_expect(start > __atomic_load_n(&pLoopFrame->end, __ATOMIC_SEQ_CST), 0)) {
        ReadyDeque *deques = w->g->deques;
        worker_id self = w->self;
        deque_lock_self(deques, self);
        // no need for a fence because we now have exclusive access
        // also, the lock already fenced (it should have??)
        if (start > __atomic_load_n(&pLoopFrame->end, __ATOMIC_SEQ_CST)) {
            pLoopFrame->start--;
            deque_unlock_self(deques, self);
            return FAIL_ITERATION;
        }
        deque_unlock_self(deques, self);
    }

    // TODO perhaps the optimization if LF is left empty

    return SUCCESS_ITERATION;
}

/* Chunking policy "stride" (lf-policy/stride): the loop frame's start and end count iterations, not chunks, and a
 * claim moves start by the grainsize. The last claim of a loop frame, the one that would move start past end, runs the
 * partial chunk [start, end) instead. A thief splits [start, end) at the chunk boundary at or below its midpoint (the
 * loop frame stores the grainsize, see split_loop_frame), so every piece starts at a multiple of the grainsize and only
 * the piece that ends at the loop's end has a partial chunk (lf-policy/stride-aligned). There is no separate remainder
 * chunk.
 * Assumes start + grainsize does not overflow (iteration counts below 2^64 - 2^32).
 */

// The first chunk of an inner loop frame, before the loop frame is pushed on the deque (no thief can see it yet).
static inline __attribute__((always_inline)) __cilkrts_iteration_return
grab_first_chunk(__cilkrts_inner_loop_frame *lf, __cilkrts_loop_frame *pLoopFrame, unsigned int grainsize,
                 uint64_t *lo, uint64_t *hi) {
    CILK_ASSERT(__cilkrts_is_inner_loop(&lf->sf));
    CILK_ASSERT(__cilkrts_is_loop(&pLoopFrame->sf));
    CILK_ASSERT(pLoopFrame == lf->parentLF);
    CILK_ASSERT((lf->sf.flags & CILK_FRAME_DETACHED) == 0);

    uint64_t start = pLoopFrame->start, end = pLoopFrame->end;
    if (start >= end)
        return FAIL_ITERATION;
    *lo = start;
    if (end - start <= grainsize) {
        pLoopFrame->start = *hi = end;
        return SUCCESS_LAST_ITERATION;
    }
    pLoopFrame->start = *hi = start + grainsize;
    return SUCCESS_ITERATION;
}

// The THESE protocol of __cilkrts_loop_frame_next, with start moved by the grainsize. On a conflict with a thief (start
// moved past end), the deque lock decides: if iterations [old start, end) are left, they are the last (partial) chunk.
static ATTR_POP_LF __cilkrts_iteration_return
loop_frame_next_chunk(__cilkrts_inner_loop_frame *lf, __cilkrts_loop_frame *pLoopFrame, unsigned int grainsize,
                      uint64_t *lo, uint64_t *hi) {
    __cilkrts_worker *w = get_worker_from_stack(&lf->sf);
    CILK_ASSERT(CHECK_CILK_FRAME_MAGIC(w->g, &lf->sf));
    CILK_ASSERT(w == __cilkrts_get_tls_worker());
    CILK_ASSERT(lf->sf.flags & CILK_FRAME_DETACHED);
    CILK_ASSERT(lf->parentLF == pLoopFrame);
    CILK_ASSERT(w->tail == w->l->shadow_stack || *(w->tail - 1) == &pLoopFrame->sf);

    // we just need to make sure that the load of end happens after store of start
    uint64_t start = __atomic_load_n(&pLoopFrame->start, __ATOMIC_RELAXED);
    uint64_t next = start + grainsize;
    __atomic_store_n(&pLoopFrame->start, next, __ATOMIC_SEQ_CST);

    // (B) next == end: [start, next) is the last chunk; return SUCCESS_LAST_ITERATION without the lock, so that the caller
    // does not call us once more just to fail. Safe without the lock: end is only above its value when a thief's split
    // fails, which needs the thief to read start > its midpoint, impossible for a midpoint of next (start never exceeds
    // next). A partial chunk (next > end) still needs the lock: then start is above end, and a thief that read it can
    // set end tentatively above the loop's real end.
    uint64_t end = __atomic_load_n(&pLoopFrame->end, __ATOMIC_SEQ_CST);
    if (__builtin_expect(next >= end, 0)) {
        if (next == end) {
            *lo = start, *hi = next;
            return SUCCESS_LAST_ITERATION;
        }
        ReadyDeque *deques = w->g->deques;
        worker_id self = w->self;
        deque_lock_self(deques, self);
        // exclusive access now: a thief splits only while holding our deque lock
        end = pLoopFrame->end;
        if (next > end) {
            if (start < end) { // the partial chunk [start, end) is left: take it, it is the last one
                pLoopFrame->start = end;
                deque_unlock_self(deques, self);
                *lo = start, *hi = end;
                return SUCCESS_LAST_ITERATION;
            }
            pLoopFrame->start = start;
            deque_unlock_self(deques, self);
            return FAIL_ITERATION;
        }
        deque_unlock_self(deques, self);
        // end can be back above next: a thief's failed split restores the end it had lowered tentatively
        if (next == end) {
            *lo = start, *hi = next;
            return SUCCESS_LAST_ITERATION;
        }
        // next < end: fall through to the common return. Every path that continues the loop then returns the constant
        // SUCCESS_ITERATION, so the caller's loop test folds into the next/end compare once this is inlined; a computed
        // status here leaves a test of the status register on the fast path.
    }

    *lo = start, *hi = next;
    return SUCCESS_ITERATION;
}

/* We handle both types of loops with the same function: the loop frame covers the iterations [0, count + inclusive),
 * claimed in chunks of grainsize iterations (see loop_frame_next_chunk), and body gets [lo, hi - inclusive] for an
 * inclusive loop. An inclusive loop up to the maximum value would overflow count + inclusive.
 */

// we cannot inline this function because of local variables
static void __attribute__ ((noinline))
__cilkrts_cilk_loop_helper64(void *data, __cilk_abi_f64_t body, unsigned int grainsize, int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    // We are entered after the setjmp in cilk_for_loop_*, so this is the loop frame
    // we are resumed in; it does not change while we run.
    __cilkrts_loop_frame *parent = (__cilkrts_loop_frame *)__cilkrts_current_fh->current_stack_frame;
    uint64_t lo, hi;
    __cilkrts_inner_loop_frame inner_lf;
    __cilkrts_enter_inner_loop_frame(&inner_lf, parent);

    __cilkrts_iteration_return status = grab_first_chunk(&inner_lf, parent, grainsize, &lo, &hi);
    if (status == SUCCESS_ITERATION) {
        __cilkrts_detach(&inner_lf.sf, &parent->sf); // push the parent loop_frame to the deque

        do {
            body(data, lo, hi - inclusive);
            status = loop_frame_next_chunk(&inner_lf, parent, grainsize, &lo, &hi);
        } while (status == SUCCESS_ITERATION);
    }

    if (status == SUCCESS_LAST_ITERATION) {
        body(data, lo, hi - inclusive);
    }

    // local loop frame might have been modified if we have a nested loop inside loop body
    get_worker_from_stack(&inner_lf.sf)->local_loop_frame = parent;
    CILK_ASSERT(local_lf() == parent);

    // The inner loop frame is not a spawner, so if it was never detached there
    // is nothing to pop.
    if (inner_lf.sf.flags & CILK_FRAME_DETACHED)
        __cilk_helper_epilogue(&inner_lf.sf, &parent->sf, /* spawner */ false);
}

static void cilk_for_loop_64(__cilk_abi_f64_t body, void *data, uint64_t end, unsigned int grain, int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    __cilkrts_loop_frame lf;
    __cilkrts_enter_loop_frame(&lf, 0, end, grain);

    // cilk_for(int i = low; i < high; ++i) {

    // Contains the setjmp. We continue to the loop helper in both setjmp cases.
    __cilk_prepare_spawn(&lf.sf);

    __cilkrts_cilk_loop_helper64(data, body, grain, inclusive);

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
    // no remainder: the last claim of each loop frame takes the partial chunk
    cilk_for_loop_64(body, data, (uint64_t) count + inclusive, grain, inclusive);
}

/**
 * 32-bit versions
 */

// we cannot inline this function because of local variables
static void __attribute__ ((noinline))
__cilkrts_cilk_loop_helper32(void *data, __cilk_abi_f32_t body, unsigned int grainsize, int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    // We are entered after the setjmp in cilk_for_loop_*, so this is the loop frame
    // we are resumed in; it does not change while we run.
    __cilkrts_loop_frame *parent = (__cilkrts_loop_frame *)__cilkrts_current_fh->current_stack_frame;
    uint64_t lo, hi;
    __cilkrts_inner_loop_frame inner_lf;
    __cilkrts_enter_inner_loop_frame(&inner_lf, parent);

    __cilkrts_iteration_return status = grab_first_chunk(&inner_lf, parent, grainsize, &lo, &hi);
    if (status == SUCCESS_ITERATION) {
        __cilkrts_detach(&inner_lf.sf, &parent->sf); // push the parent loop_frame to the deque

        do {
            body(data, lo, hi - inclusive);
            status = loop_frame_next_chunk(&inner_lf, parent, grainsize, &lo, &hi);
        } while (status == SUCCESS_ITERATION);
    }

    if (status == SUCCESS_LAST_ITERATION) {
        body(data, lo, hi - inclusive);
    }

    // local loop frame might have been modified if we have a nested loop inside loop body
    get_worker_from_stack(&inner_lf.sf)->local_loop_frame = parent;
    CILK_ASSERT(local_lf() == parent);

    // The inner loop frame is not a spawner, so if it was never detached there
    // is nothing to pop.
    if (inner_lf.sf.flags & CILK_FRAME_DETACHED)
        __cilk_helper_epilogue(&inner_lf.sf, &parent->sf, /* spawner */ false);
}

static void cilk_for_loop_32(__cilk_abi_f32_t body, void *data, uint64_t end, unsigned int grain, int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    __cilkrts_loop_frame lf;
    __cilkrts_enter_loop_frame(&lf, 0, end, grain);

    // cilk_for(int i = low; i < high; ++i) {

    // Contains the setjmp. We continue to the loop helper in both setjmp cases.
    __cilk_prepare_spawn(&lf.sf);

    __cilkrts_cilk_loop_helper32(data, body, grain, inclusive);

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
    // no remainder: the last claim of each loop frame takes the partial chunk
    cilk_for_loop_32(body, data, (uint64_t) count + inclusive, grain, inclusive);
}
