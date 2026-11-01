/*
 * Copyright 2023 Adaptive Financial Consulting Limited.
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

#include <gtest/gtest.h>
#include <limits>
#include <thread>

extern "C"
{
#include "concurrent/aeron_atomic.h"
}

TEST(AtomicTest, testGetAndAddInt64)
{
    int64_t var = 0;
    int64_t res;

    AERON_GET_AND_ADD_INT64(res, var, 1);
    ASSERT_EQ(0, res);
    ASSERT_EQ(1, var);

    AERON_GET_AND_ADD_INT64(res, var, -1);
    ASSERT_EQ(1, res);
    ASSERT_EQ(0, var);

    AERON_GET_AND_ADD_INT64(res, var, INT64_MAX);
    ASSERT_EQ(0, res);
    ASSERT_EQ(INT64_MAX, var);

    AERON_GET_AND_ADD_INT64(res, var, -INT64_MAX);
    ASSERT_EQ(INT64_MAX, res);
    ASSERT_EQ(0, var);
}

namespace
{
template<typename T>
void checkAcquireReleaseScalar()
{
    volatile T value = {};
    const T values[] = { T{}, std::numeric_limits<T>::lowest(), std::numeric_limits<T>::max() };
    for (T expected : values)
    {
        T observed = {};
        AERON_SET_RELEASE(value, expected);
        AERON_GET_ACQUIRE(observed, value);
        EXPECT_EQ(expected, observed);
    }
}
}

TEST(AtomicTest, acquireReleasePreservesAllSupportedScalarWidths)
{
    checkAcquireReleaseScalar<int8_t>();
    checkAcquireReleaseScalar<uint8_t>();
    checkAcquireReleaseScalar<int16_t>();
    checkAcquireReleaseScalar<uint16_t>();
    checkAcquireReleaseScalar<int32_t>();
    checkAcquireReleaseScalar<uint32_t>();
    checkAcquireReleaseScalar<int64_t>();
    checkAcquireReleaseScalar<uint64_t>();
}

TEST(AtomicTest, acquireReleasePreservesPointerAndBooleanValues)
{
    int values[2] = {};
    int *volatile pointer = nullptr;
    int *const pointers[] = { nullptr, &values[0], &values[1] };
    for (int *expected : pointers)
    {
        int *observed = nullptr;
        AERON_SET_RELEASE(pointer, expected);
        AERON_GET_ACQUIRE(observed, pointer);
        EXPECT_EQ(expected, observed);
    }
    checkAcquireReleaseScalar<bool>();
}

TEST(AtomicTest, acquireReleaseEvaluatesPublicationOperandsOnce)
{
    volatile int64_t values[3] = {};
    int writeIndex = 0;
    int sourceCalls = 0;
    AERON_SET_RELEASE(values[writeIndex++], ++sourceCalls);
    EXPECT_EQ(1, writeIndex);
    EXPECT_EQ(1, sourceCalls);
    int readIndex = 0;
    int destinationIndex = 0;
    int64_t results[3] = {};
    AERON_GET_ACQUIRE(results[destinationIndex++], values[readIndex++]);
    EXPECT_EQ(1, destinationIndex);
    EXPECT_EQ(1, readIndex);
    EXPECT_EQ(1, results[0]);
}

TEST(AtomicTest, acquireReleaseHandoffPublishesPayloadBeforeNotification)
{
    volatile int32_t ready = 0;
    volatile int32_t consumed = 0;
    int32_t payload = 0;
    const int32_t iterations = 10000;
    std::thread producer([&]()
    {
        for (int32_t sequence = 1; sequence <= iterations; sequence++)
        {
            int32_t acknowledged;
            do
            {
                AERON_GET_ACQUIRE(acknowledged, consumed);
                std::this_thread::yield();
            }
            while (acknowledged != sequence - 1);
            payload = sequence;
            AERON_SET_RELEASE(ready, sequence);
        }
    });
    for (int32_t sequence = 1; sequence <= iterations; sequence++)
    {
        int32_t published;
        do
        {
            AERON_GET_ACQUIRE(published, ready);
            std::this_thread::yield();
        }
        while (published != sequence);
        EXPECT_EQ(sequence, payload);
        AERON_SET_RELEASE(consumed, sequence);
    }
    producer.join();
}
