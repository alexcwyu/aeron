/*
 * Copyright 2014-2025 Real Logic Limited.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * https://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef AERON_ATOMIC64_C11_H
#define AERON_ATOMIC64_C11_H

#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>

#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wc11-extensions"
#endif

// DEV-699: native publication uses lock-free atomics on naturally aligned fields, retaining the wire layout.
// Packed descriptors retain four-byte type alignment; their atomic field offsets and backing buffers are naturally aligned.
#define AERON_GET_ACQUIRE(dst, src)                                           \
do                                                                            \
{                                                                             \
    AERON_ATOMIC_ASSERT_VOLATILE_LVALUE(                                      \
        src,                                                                  \
        "AERON_GET_ACQUIRE: src must be a volatile lvalue"); \
    _Static_assert(__atomic_always_lock_free(sizeof(src), 0), "Aeron atomic load must be lock-free"); \
    dst = __atomic_load_n(                                                    \
        (__typeof__(&(src)))__builtin_assume_aligned((const void *)&(src), __alignof__(__typeof__(src))), \
        __ATOMIC_ACQUIRE);                                                    \
}                                                                             \
while (false)

#define AERON_SET_RELEASE(dst, src)                                           \
do                                                                            \
{                                                                             \
    AERON_ATOMIC_ASSERT_VOLATILE_LVALUE(                                      \
        dst,                                                                  \
        "AERON_SET_RELEASE: dst must be a volatile lvalue"); \
    _Static_assert(__atomic_always_lock_free(sizeof(dst), 0), "Aeron atomic store must be lock-free"); \
    __atomic_store_n(                                                         \
        (__typeof__(&(dst)))__builtin_assume_aligned((const void *)&(dst), __alignof__(__typeof__(dst))), \
        (src), __ATOMIC_RELEASE);                                             \
}                                                                             \
while (false)

#define AERON_GET_AND_ADD_INT64(original, dst, value)                         \
do                                                                            \
{                                                                             \
    original = atomic_fetch_add((_Atomic(int64_t) *)&dst, value);             \
}                                                                             \
while (false)                                                                 \

#define AERON_GET_AND_ADD_INT32(original, dst, value)                         \
do                                                                            \
{                                                                             \
    original = atomic_fetch_add((_Atomic(int32_t) *)&dst, value);             \
}                                                                             \
while (false)                                                                 \

inline bool aeron_cas_int64(volatile int64_t *dst, int64_t expected, int64_t desired)
{
    return atomic_compare_exchange_strong((_Atomic(int64_t) *)dst, &expected, desired);
}

inline bool aeron_cas_uint64(volatile uint64_t *dst, uint64_t expected, uint64_t desired)
{
    return atomic_compare_exchange_strong((_Atomic(uint64_t) *)dst, &expected, desired);
}

inline bool aeron_cas_int32(volatile int32_t *dst, int32_t expected, int32_t desired)
{
    return atomic_compare_exchange_strong((_Atomic(int32_t) *)dst, &expected, desired);
}

inline void aeron_acquire(void)
{
    atomic_thread_fence(memory_order_acquire);
}

inline void aeron_release(void)
{
    atomic_thread_fence(memory_order_release);
}

// intentionally commented out, but kept in if we ever make the GET_AND_FETCH into inline functions, then can be used.
//#if defined(__clang__)
//#pragma clang diagnostic pop
//#endif

/*-------------------------------------
 *  Alignment
 *-------------------------------------
 * Note: May not work on local variables.
 * http://gcc.gnu.org/bugzilla/show_bug.cgi?id=24691
 */
#define AERON_DECL_ALIGNED(declaration, amt) declaration __attribute__((aligned(amt)))

#endif //AERON_ATOMIC64_C11_H
