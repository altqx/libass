/*
 * This file is part of libass.
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef LIBASS_ATOMIC_H
#define LIBASS_ATOMIC_H

// The few atomic operations that event shards need. MSVC only has C11 atomics
// behind an experimental option, so use its intrinsics there.

#if defined(HAVE_C11_ATOMICS)

#include <stdatomic.h>

#define HAVE_ATOMICS 1
typedef atomic_uint AtomicUint;

static inline unsigned atomic_get(AtomicUint *v)
{
    return atomic_load_explicit(v, memory_order_relaxed);
}

static inline void atomic_set(AtomicUint *v, unsigned value)
{
    atomic_store_explicit(v, value, memory_order_relaxed);
}

static inline unsigned atomic_next(AtomicUint *v)
{
    return atomic_fetch_add_explicit(v, 1, memory_order_relaxed);
}

static inline bool atomic_try_lock(AtomicUint *v)
{
    return !atomic_exchange_explicit(v, 1, memory_order_acquire);
}

static inline void atomic_unlock(AtomicUint *v)
{
    atomic_store_explicit(v, 0, memory_order_release);
}

#elif defined(_MSC_VER)

#include <intrin.h>

#define HAVE_ATOMICS 1
typedef volatile long AtomicUint;

static inline unsigned atomic_get(AtomicUint *v)
{
    return *v;
}

static inline void atomic_set(AtomicUint *v, unsigned value)
{
    _InterlockedExchange(v, value);
}

static inline unsigned atomic_next(AtomicUint *v)
{
    return _InterlockedExchangeAdd(v, 1);
}

static inline bool atomic_try_lock(AtomicUint *v)
{
    return !_InterlockedExchange(v, 1);
}

static inline void atomic_unlock(AtomicUint *v)
{
    _InterlockedExchange(v, 0);
}

#else
#define HAVE_ATOMICS 0
#endif

#endif                          /* LIBASS_ATOMIC_H */
