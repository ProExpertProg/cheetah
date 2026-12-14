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

/* Chunking policy "first" (lf-policy/first). We handle both types of loops with the same function: the loop has
 * count + inclusive iterations = q * grainsize + rem. The uneven chunk [0, rem) comes first, then the loop frame's q
 * chunks [rem + k * grainsize, rem + (k + 1) * grainsize); body gets [lo, hi - inclusive] for an inclusive loop. The
 * remainder is run only by the first entry into the loop (the setjmp in cilk_for_loop_* returns 0), not by a thief that
 * resumes a split of the loop frame. It runs alone: the first entry takes [0, rem) as its first chunk without claiming
 * one of the loop frame's chunks (grab_first_chunk) and pushes the loop frame before running it, so all q chunks,
 * chunk 0 included, can be stolen meanwhile. (lf-policy/first claims chunk 0 first and runs the remainder and chunk 0
 * in series.)
 * There is no separately spawned remainder.
 */

// __cilkrts_grab_first_iteration for this policy, returning the first chunk as [*i, *j) (called before the loop frame is
// pushed, so start and end are read and written plainly): on the first entry of a loop with a remainder, the remainder
// [0, rem), without claiming a chunk of the loop frame; otherwise it claims the next chunk. SUCCESS_ITERATION if the loop
// frame has chunks left (push it), SUCCESS_LAST_ITERATION if [*i, *j) is the last work, FAIL_ITERATION if there is none.
// The next chunk after [*i, *j) is always [*j, *j + grainsize): a first entry starts at chunk 0, which begins at rem.
static inline __attribute__((always_inline)) __cilkrts_iteration_return
grab_first_chunk(__cilkrts_loop_frame *parent, int first, uint64_t rem, unsigned int grainsize, uint64_t *i, uint64_t *j) {
    uint64_t start = parent->start, end = parent->end;
    if (first && rem) {
        CILK_ASSERT(start == 0);
        *i = 0, *j = rem;
        return start < end ? SUCCESS_ITERATION : SUCCESS_LAST_ITERATION;
    }
    if (start >= end)
        return FAIL_ITERATION;
    parent->start = start + 1;
    *i = rem + start * grainsize, *j = *i + grainsize;
    return start + 1 < end ? SUCCESS_ITERATION : SUCCESS_LAST_ITERATION;
}

// we cannot inline this function because of local variables
static void __attribute__ ((noinline))
__cilkrts_cilk_loop_helper64(void *data, __cilk_abi_f64_t body, uint64_t rem, int first, unsigned int grainsize,
                             int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    // We are entered after the setjmp in cilk_for_loop_*, so this is the loop frame
    // we are resumed in; it does not change while we run.
    __cilkrts_loop_frame *parent = (__cilkrts_loop_frame *)__cilkrts_current_fh->current_stack_frame;
    uint64_t i, j; // the chunk to run, [i, j)
    __cilkrts_inner_loop_frame inner_lf;
    __cilkrts_enter_inner_loop_frame(&inner_lf, parent);

    __cilkrts_iteration_return status = grab_first_chunk(parent, first, rem, grainsize, &i, &j);
    if (status == SUCCESS_ITERATION) {
        __cilkrts_detach(&inner_lf.sf, &parent->sf); // push the parent loop_frame to the deque

        do {
            body(data, i, j - inclusive);
            status = __cilkrts_loop_frame_next(&inner_lf, parent);
            i = j, j += grainsize;
        } while (status == SUCCESS_ITERATION);
    }

    if (status == SUCCESS_LAST_ITERATION) {
        body(data, i, j - inclusive);
    }

    // local loop frame might have been modified if we have a nested loop inside loop body
    get_worker_from_stack(&inner_lf.sf)->local_loop_frame = parent;
    CILK_ASSERT(local_lf() == parent);

    // The inner loop frame is not a spawner, so if it was never detached there
    // is nothing to pop.
    if (inner_lf.sf.flags & CILK_FRAME_DETACHED)
        __cilk_helper_epilogue(&inner_lf.sf, &parent->sf, /* spawner */ false);
}

static void cilk_for_loop_64(__cilk_abi_f64_t body, void *data, uint64_t end, uint64_t rem, unsigned int grain,
                            int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    __cilkrts_loop_frame lf;
    __cilkrts_enter_loop_frame(&lf, 0, end);

    // cilk_for(int i = low; i < high; ++i) {

    // Contains the setjmp. We continue to the loop helper in both setjmp cases: it returns 0 when we enter the loop
    // for the first time, nonzero when a thief resumes this loop frame after splitting it. Only the first entry runs
    // the remainder.
    int resumed = __cilk_prepare_spawn(&lf.sf);

    __cilkrts_cilk_loop_helper64(data, body, rem, !resumed, grain, inclusive);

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
    // count + inclusive iterations = q * grain + rem, computed from count = q * grain + r without forming count + 1
    // (which overflows for an inclusive loop up to the maximum value)
    uint64_t q, rem;

    if (grain == 1) {
        q = count;
        rem = 0;
    } else if (((grain - 1) & grain) == 0) { // power of 2 grainsize
        q = count >> __builtin_ctz(grain); // trailing zeroes intrinsic
        rem = count & (grain - 1);
    } else {
        q = count / grain, rem = count % grain;
    }

    // sanity check
    CILK_ASSERT(q == count / grain);
    CILK_ASSERT(rem == count % grain);

    rem += inclusive;
    // The extra iteration of an inclusive loop can complete a chunk. Only with grain 1 and count at the maximum would
    // q + 1 overflow: then the remainder stays a whole chunk of one iteration, [0, 0], and the chunks start at 1.
    if (rem == grain && q != UINT64_MAX) {
        q++;
        rem = 0;
    }

    cilk_for_loop_64(body, data, q, rem, grain, inclusive);
}

/**
 * 32-bit versions
 */

// we cannot inline this function because of local variables
static void __attribute__ ((noinline))
__cilkrts_cilk_loop_helper32(void *data, __cilk_abi_f32_t body, uint32_t rem, int first, unsigned int grainsize,
                             int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    // We are entered after the setjmp in cilk_for_loop_*, so this is the loop frame
    // we are resumed in; it does not change while we run.
    __cilkrts_loop_frame *parent = (__cilkrts_loop_frame *)__cilkrts_current_fh->current_stack_frame;
    uint64_t i, j; // the chunk to run, [i, j)
    __cilkrts_inner_loop_frame inner_lf;
    __cilkrts_enter_inner_loop_frame(&inner_lf, parent);

    __cilkrts_iteration_return status = grab_first_chunk(parent, first, rem, grainsize, &i, &j);
    if (status == SUCCESS_ITERATION) {
        __cilkrts_detach(&inner_lf.sf, &parent->sf); // push the parent loop_frame to the deque

        do {
            body(data, i, j - inclusive);
            status = __cilkrts_loop_frame_next(&inner_lf, parent);
            i = j, j += grainsize;
        } while (status == SUCCESS_ITERATION);
    }

    if (status == SUCCESS_LAST_ITERATION) {
        body(data, i, j - inclusive);
    }

    // local loop frame might have been modified if we have a nested loop inside loop body
    get_worker_from_stack(&inner_lf.sf)->local_loop_frame = parent;
    CILK_ASSERT(local_lf() == parent);

    // The inner loop frame is not a spawner, so if it was never detached there
    // is nothing to pop.
    if (inner_lf.sf.flags & CILK_FRAME_DETACHED)
        __cilk_helper_epilogue(&inner_lf.sf, &parent->sf, /* spawner */ false);
}

static void cilk_for_loop_32(__cilk_abi_f32_t body, void *data, uint32_t end, uint32_t rem, unsigned int grain,
                            int inclusive) {
    FORCE_VAR_SIZED_FRAME();
    __cilkrts_loop_frame lf;
    __cilkrts_enter_loop_frame(&lf, 0, end);

    // cilk_for(int i = low; i < high; ++i) {

    // Contains the setjmp. We continue to the loop helper in both setjmp cases: it returns 0 when we enter the loop
    // for the first time, nonzero when a thief resumes this loop frame after splitting it. Only the first entry runs
    // the remainder.
    int resumed = __cilk_prepare_spawn(&lf.sf);

    __cilkrts_cilk_loop_helper32(data, body, rem, !resumed, grain, inclusive);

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
    // count + inclusive iterations = q * grain + rem, computed from count = q * grain + r without forming count + 1
    // (which overflows for an inclusive loop up to the maximum value)
    uint32_t q, rem;

    if (grain == 1) {
        q = count;
        rem = 0;
    } else if (((grain - 1) & grain) == 0) { // power of 2 grainsize
        q = count >> __builtin_ctz(grain); // trailing zeroes intrinsic
        rem = count & (grain - 1);
    } else {
        q = count / grain, rem = count % grain;
    }

    // sanity check
    CILK_ASSERT(q == count / grain);
    CILK_ASSERT(rem == count % grain);

    rem += inclusive;
    // The extra iteration of an inclusive loop can complete a chunk. Only with grain 1 and count at the maximum would
    // q + 1 overflow: then the remainder stays a whole chunk of one iteration, [0, 0], and the chunks start at 1.
    if (rem == grain && q != UINT32_MAX) {
        q++;
        rem = 0;
    }

    cilk_for_loop_32(body, data, q, rem, grain, inclusive);
}
