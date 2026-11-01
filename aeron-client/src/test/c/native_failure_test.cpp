#include <gtest/gtest.h>
#include <array>
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <string>
#include <utility>
#include <vector>
#include <thread>
#include <chrono>
extern "C"
{
#include "aeron_alloc.h"
#include "aeron_fragment_assembler.h"
#include "collections/aeron_int64_to_ptr_hash_map.h"
#include "collections/aeron_array_to_ptr_hash_map.h"
#include "concurrent/aeron_distinct_error_log.h"
#include "reports/aeron_loss_reporter.h"
#include "util/aeron_parse_util.h"
#include "uri/aeron_uri_string_builder.h"
#include "aeron_cnc_file_descriptor.h"
#include "aeron_client_conductor.h"
#include "aeron_subscription.h"
#include "util/aeron_error.h"
#include "util/aeron_fileutil.h"
#include "aeron_client.h"
int aeron_client_conductor_test_reap_archive_abandoned(aeron_client_conductor_t *);
}

static int64_t driver_timeout_epoch_ms;
static int64_t driver_timeout_nano_ns;
static std::vector<int64_t> driver_timeout_epoch_script;
static size_t driver_timeout_epoch_reads;

struct AllocationReset { ~AllocationReset() { aeron_alloc_fail_after(-1); } };

struct HandlerLifecycleThreads
{
    aeron_client_conductor_t &conductor;
    aeron_error_handler_t saved_error_handler;
    void *saved_error_handler_clientd;
    std::atomic<bool> caller_returned{false};
    std::atomic<bool> entered{false};
    std::atomic<bool> release{false};
    int callback_error = 0;
    std::thread caller;
    std::thread owner;

    explicit HandlerLifecycleThreads(aeron_client_conductor_t &conductor) :
        conductor(conductor),
        saved_error_handler(conductor.error_handler),
        saved_error_handler_clientd(conductor.error_handler_clientd)
    {
    }

    void join()
    {
        release.store(true, std::memory_order_release);
        if (owner.joinable()) { owner.join(); }
        if (caller.joinable()) { caller.join(); }
    }

    ~HandlerLifecycleThreads()
    {
        join();
        conductor.error_handler = saved_error_handler;
        conductor.error_handler_clientd = saved_error_handler_clientd;
    }
};

static bool waitForHandlerCommand(aeron_client_conductor_t &conductor, const std::atomic<bool> &caller_returned)
{
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (0 == aeron_mpsc_rb_size(conductor.command_rb) &&
        !caller_returned.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return 0 < aeron_mpsc_rb_size(conductor.command_rb);
}

static int64_t driver_timeout_epoch_clock()
{
    const size_t index = driver_timeout_epoch_reads++;
    if (!driver_timeout_epoch_script.empty())
    {
        return driver_timeout_epoch_script[std::min(index, driver_timeout_epoch_script.size() - 1)];
    }
    return driver_timeout_epoch_ms;
}

class NativeDriverTimeoutTest : public testing::Test
{
protected:
    aeron_context_t *context = nullptr;
    aeron_mapped_file_t file{};
    aeron_mapped_file_t connected{};
    aeron_mpsc_rb_t driver_ring{};
    aeron_client_conductor_t conductor{};
    bool conductor_initialized = false;
    std::string directory;
    int error_code = 0;
    std::string error_message;

    void SetUp() override
    {
        driver_timeout_epoch_ms = 1;
        driver_timeout_nano_ns = 0;
        driver_timeout_epoch_script.clear();
        driver_timeout_epoch_reads = 0;
        char temporary[AERON_MAX_PATH]{};
        aeron_temp_filename(temporary, sizeof(temporary));
        directory = temporary;
        ASSERT_EQ(0, aeron_mkdir_recursive(directory.c_str(), 0700));
        ASSERT_EQ(0, aeron_context_init(&context));
        ASSERT_EQ(0, aeron_context_set_dir(context, directory.c_str()));
        context->epoch_clock = driver_timeout_epoch_clock;
        context->nano_clock = [] { return driver_timeout_nano_ns; };
        context->idle_sleep_duration_ns = 0;
        context->keepalive_interval_ns = 0;
        context->error_handler = [](void *clientd, int code, const char *message)
        {
            auto *fixture = static_cast<NativeDriverTimeoutTest *>(clientd);
            fixture->error_code = code;
            fixture->error_message = message;
        };
        context->error_handler_clientd = this;
        ASSERT_EQ(0, aeron_context_set_use_conductor_agent_invoker(context, true));

        const int32_t driver_length = 1024 + AERON_RB_TRAILER_LENGTH;
        const int32_t clients_length = 1024 + AERON_BROADCAST_BUFFER_TRAILER_LENGTH;
        const int32_t values_length = 4096;
        const int32_t metadata_length = AERON_COUNTERS_METADATA_BUFFER_LENGTH(values_length);
        file.length = aeron_cnc_computed_length(
            driver_length + clients_length + values_length + metadata_length + 4096, 4096);
        char filename[AERON_MAX_PATH]{};
        ASSERT_GE(aeron_cnc_resolve_filename(directory.c_str(), filename, sizeof(filename)), 0);
        ASSERT_EQ(0, aeron_map_new_file(&file, filename, true, 4096));
        auto *metadata = static_cast<aeron_cnc_metadata_t *>(file.addr);
        metadata->to_driver_buffer_length = driver_length;
        metadata->to_clients_buffer_length = clients_length;
        metadata->counter_values_buffer_length = values_length;
        metadata->counter_metadata_buffer_length = metadata_length;
        metadata->error_log_buffer_length = 4096;
        metadata->client_liveness_timeout = 1000000000;
        metadata->start_timestamp = 1;
        metadata->pid = 101;
        AERON_SET_RELEASE(metadata->cnc_version, AERON_CNC_VERSION);
        ASSERT_EQ(0, aeron_mpsc_rb_init(&driver_ring, aeron_cnc_to_driver_buffer(metadata), driver_length));
        aeron_mpsc_rb_consumer_heartbeat_time(&driver_ring, 1);
    }

    void TearDown() override
    {
        if (conductor_initialized)
        {
            aeron_client_conductor_on_close(&conductor);
        }
        if (context != nullptr) { context->cnc_map = {}; }
        aeron_unmap(&connected);
        aeron_unmap(&file);
        aeron_context_close(context);
        if (!directory.empty()) { aeron_delete_directory(directory.c_str()); }
    }

    void initConductor(uint64_t timeout_ms, int64_t heartbeat_ms)
    {
        ASSERT_EQ(0, aeron_context_set_driver_timeout_ms(context, timeout_ms));
        context->cnc_map = file;
        aeron_mpsc_rb_consumer_heartbeat_time(&driver_ring, heartbeat_ms);
        ASSERT_EQ(0, aeron_client_conductor_init(&conductor, context));
        conductor_initialized = true;
        driver_timeout_nano_ns = 1;
    }
};

TEST_F(NativeDriverTimeoutTest, connectAcceptsMaximumTimeoutAtPositiveEpoch)
{
    ASSERT_EQ(0, aeron_context_set_driver_timeout_ms(context, INT64_MAX));
    EXPECT_EQ(0, aeron_client_connect_to_driver(&connected, context));
}

TEST_F(NativeDriverTimeoutTest, connectAcceptsMaximumTimeoutAtNegativeCustomEpoch)
{
    ASSERT_EQ(0, aeron_context_set_driver_timeout_ms(context, INT64_MAX));
    driver_timeout_epoch_ms = -10;
    aeron_mpsc_rb_consumer_heartbeat_time(&driver_ring, -10);
    EXPECT_EQ(0, aeron_client_connect_to_driver(&connected, context));
}

TEST_F(NativeDriverTimeoutTest, connectMissingFileTimesOutStrictlyAfterWrappedDeadline)
{
    ASSERT_EQ(0, aeron_context_set_driver_timeout_ms(context, 10));
    ASSERT_EQ(0, aeron_context_set_dir(context, (directory + "/missing").c_str()));
    driver_timeout_epoch_script = {INT64_MAX - 5, INT64_MIN + 4, INT64_MIN + 5};
    EXPECT_EQ(-1, aeron_client_connect_to_driver(&connected, context));
    EXPECT_EQ(-AERON_CLIENT_ERROR_DRIVER_TIMEOUT, aeron_errcode());
    EXPECT_EQ(3u, driver_timeout_epoch_reads);
}

TEST_F(NativeDriverTimeoutTest, connectUninitialisedVersionTimesOutStrictlyAfterWrappedDeadline)
{
    ASSERT_EQ(0, aeron_context_set_driver_timeout_ms(context, 10));
    auto *metadata = static_cast<aeron_cnc_metadata_t *>(file.addr);
    AERON_SET_RELEASE(metadata->cnc_version, 0);
    driver_timeout_epoch_script = {INT64_MAX - 5, INT64_MIN + 4, INT64_MIN + 5};
    EXPECT_EQ(-1, aeron_client_connect_to_driver(&connected, context));
    EXPECT_EQ(-AERON_CLIENT_ERROR_CLIENT_TIMEOUT, aeron_errcode());
    EXPECT_EQ(3u, driver_timeout_epoch_reads);
}

TEST_F(NativeDriverTimeoutTest, connectMissingHeartbeatTimesOutStrictlyAfterWrappedDeadline)
{
    ASSERT_EQ(0, aeron_context_set_driver_timeout_ms(context, 10));
    aeron_mpsc_rb_consumer_heartbeat_time(&driver_ring, 0);
    driver_timeout_epoch_script = {INT64_MAX - 5, INT64_MIN + 4, INT64_MIN + 5};
    EXPECT_EQ(-1, aeron_client_connect_to_driver(&connected, context));
    EXPECT_EQ(-AERON_CLIENT_ERROR_DRIVER_TIMEOUT, aeron_errcode());
    EXPECT_EQ(3u, driver_timeout_epoch_reads);
}

TEST_F(NativeDriverTimeoutTest, connectRejectsStaleHeartbeatAcrossSignedWrap)
{
    ASSERT_EQ(0, aeron_context_set_driver_timeout_ms(context, 10));
    aeron_mpsc_rb_consumer_heartbeat_time(&driver_ring, INT64_MAX - 5);
    driver_timeout_epoch_script = {INT64_MIN + 5, INT64_MIN + 5, INT64_MIN + 16};
    EXPECT_EQ(-1, aeron_client_connect_to_driver(&connected, context));
    EXPECT_EQ(-AERON_CLIENT_ERROR_DRIVER_TIMEOUT, aeron_errcode());
    EXPECT_EQ(3u, driver_timeout_epoch_reads);
}

TEST_F(NativeDriverTimeoutTest, conductorAcceptsMaximumTimeoutAtPositiveEpoch)
{
    initConductor(INT64_MAX, 1);
    ASSERT_TRUE(conductor_initialized);
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_FALSE(conductor.is_terminating);
    EXPECT_EQ(0, error_code);
}

TEST_F(NativeDriverTimeoutTest, conductorRegistrationDurationSaturatesForMaximumTimeout)
{
    initConductor(INT64_MAX, 1);
    ASSERT_TRUE(conductor_initialized);
    aeron_async_add_publication_t *async = nullptr;
    ASSERT_EQ(0, aeron_client_conductor_async_add_publication(&async, &conductor, "aeron:ipc", 1001)) << aeron_errmsg();
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_EQ(INT64_MIN, async->registration_deadline_ns);
    driver_timeout_nano_ns = 2;
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_EQ(AERON_CLIENT_REGISTRATION_STATUS_AWAITING, async->registration_status);
    EXPECT_EQ(0, error_code);
}

TEST_F(NativeDriverTimeoutTest, registrationKeepsItsFullTimeoutAcrossNanoClockWrap)
{
    initConductor(1, 1);
    ASSERT_TRUE(conductor_initialized);
    driver_timeout_nano_ns = INT64_MAX - 500000;
    conductor.time_of_last_service_ns = driver_timeout_nano_ns;
    conductor.time_of_last_keepalive_ns = driver_timeout_nano_ns;
    conductor.inter_service_timeout_ns = 1;
    aeron_async_add_publication_t *async = nullptr;
    ASSERT_EQ(0, aeron_client_conductor_async_add_publication(&async, &conductor, "aeron:ipc", 1001));
    ASSERT_GE(aeron_client_conductor_do_work(&conductor), 0);
    ASSERT_EQ(INT64_MIN + 499999, async->registration_deadline_ns);
    for (const int64_t now : {INT64_MAX - 499999, INT64_MIN + 499999, INT64_MIN + 500000})
    {
        driver_timeout_nano_ns = now;
        conductor.time_of_last_service_ns = now - 1;
        conductor.time_of_last_keepalive_ns = now - 1;
        ASSERT_GE(aeron_client_conductor_do_work(&conductor), 0);
        EXPECT_EQ(now == INT64_MIN + 500000 ? AERON_CLIENT_REGISTRATION_STATUS_TIMED_OUT :
            AERON_CLIENT_REGISTRATION_STATUS_AWAITING, async->registration_status);
        EXPECT_FALSE(conductor.is_terminating);
    }
}

TEST_F(NativeDriverTimeoutTest, aBackwardsNanoClockDoesNotExpireAMaximumRegistrationTimeout)
{
    initConductor(INT64_MAX, 1);
    ASSERT_TRUE(conductor_initialized);
    aeron_async_add_publication_t *async = nullptr;
    ASSERT_EQ(0, aeron_client_conductor_async_add_publication(&async, &conductor, "aeron:ipc", 1001));
    ASSERT_GE(aeron_client_conductor_do_work(&conductor), 0);
    driver_timeout_nano_ns = -1;
    conductor.time_of_last_service_ns = -2;
    conductor.time_of_last_keepalive_ns = -2;
    ASSERT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_EQ(AERON_CLIENT_REGISTRATION_STATUS_AWAITING, async->registration_status);
}

TEST_F(NativeDriverTimeoutTest, timedOutHandlerDoesNotRetainTheCallersCommand)
{
    initConductor(1, 1);
    ASSERT_TRUE(conductor_initialized);
    conductor.invoker_mode = false;
    auto *command = new aeron_client_handler_cmd_t{};
    command->type = AERON_CLIENT_HANDLER_ADD_CLOSE_HANDLER;
    command->handler.on_close_handler = [](void *) {};
    const size_t original_handlers = conductor.close_handlers.length;
    EXPECT_EQ(-1, aeron_client_conductor_async_handler(&conductor, command));
    EXPECT_EQ(ETIMEDOUT, aeron_errcode());
    delete command;
    // The caller is allowed to release its stack/temporary command after this function returns.
    // ASan catches a queued pointer into that expired storage when the conductor resumes.
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_EQ(original_handlers, conductor.close_handlers.length);
}

TEST_F(NativeDriverTimeoutTest, threadedHandlerPublishesCompletionAndCanBeRemoved)
{
    initConductor(1000, 1);
    ASSERT_TRUE(conductor_initialized);
    conductor.invoker_mode = false;
    const size_t original_handlers = conductor.close_handlers.length;
    const auto handler = +[](void *) {};
    for (const auto type : {AERON_CLIENT_HANDLER_ADD_CLOSE_HANDLER, AERON_CLIENT_HANDLER_REMOVE_CLOSE_HANDLER})
    {
        int result = -2;
        bool processed = false;
        std::atomic<bool> returned{false};
        std::thread caller([&]
        {
            aeron_client_handler_cmd_t command{};
            command.type = type;
            command.handler.on_close_handler = handler;
            result = aeron_client_conductor_async_handler(&conductor, &command);
            processed = command.processed;
            returned.store(true, std::memory_order_release);
        });
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!returned.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until)
        {
            EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        caller.join();
        EXPECT_EQ(0, result);
        EXPECT_TRUE(processed);
        EXPECT_EQ(original_handlers + (AERON_CLIENT_HANDLER_ADD_CLOSE_HANDLER == type ? 1 : 0),
            conductor.close_handlers.length);
    }
}

TEST_F(NativeDriverTimeoutTest, handlerAllocationFailureLeavesNoQueuedCommand)
{
    initConductor(1, 1);
    ASSERT_TRUE(conductor_initialized);
    conductor.invoker_mode = false;
    aeron_client_handler_cmd_t command{};
    command.type = AERON_CLIENT_HANDLER_ADD_CLOSE_HANDLER;
    aeron_alloc_fail_after(0);
    const int result = aeron_client_conductor_async_handler(&conductor, &command);
    aeron_alloc_fail_after(-1);
    EXPECT_EQ(-1, result);
    EXPECT_EQ(0, aeron_mpsc_rb_size(conductor.command_rb));
}

TEST_F(NativeDriverTimeoutTest, closingConductorReleasesAnAbandonedHandlerCommand)
{
    initConductor(1, 1);
    ASSERT_TRUE(conductor_initialized);
    conductor.invoker_mode = false;
    aeron_client_handler_cmd_t command{};
    command.type = AERON_CLIENT_HANDLER_REMOVE_CLOSE_HANDLER;
    EXPECT_EQ(-1, aeron_client_conductor_async_handler(&conductor, &command));
    ASSERT_GT(aeron_mpsc_rb_size(conductor.command_rb), 0);
    aeron_client_conductor_on_close(&conductor);
    conductor_initialized = false;
    EXPECT_EQ(0, aeron_mpsc_rb_size(conductor.command_rb));
}

TEST_F(NativeDriverTimeoutTest, closingConductorCancelsAWaitingPendingHandler)
{
    initConductor(30000, 1);
    ASSERT_TRUE(conductor_initialized);
    conductor.invoker_mode = false;
    int result = -2;
    int caller_error = 0;
    bool processed = true;
    HandlerLifecycleThreads threads(conductor);
    threads.caller = std::thread([&]
    {
        aeron_client_handler_cmd_t command{};
        command.type = AERON_CLIENT_HANDLER_ADD_CLOSE_HANDLER;
        command.handler.on_close_handler = [](void *) {};
        result = aeron_client_conductor_async_handler(&conductor, &command);
        caller_error = aeron_errcode();
        processed = command.processed;
        threads.caller_returned.store(true, std::memory_order_release);
    });
    const bool queued = waitForHandlerCommand(conductor, threads.caller_returned);
    EXPECT_TRUE(queued);
    if (queued)
    {
        EXPECT_FALSE(threads.caller_returned.load(std::memory_order_acquire));
        aeron_client_conductor_on_close(&conductor);
        conductor_initialized = false;
    }
    // On a coordination failure, join the timed caller before the fixture tears the conductor down.
    threads.join();
    EXPECT_EQ(-1, result);
    EXPECT_EQ(ECANCELED, caller_error);
    EXPECT_FALSE(processed);
    EXPECT_EQ(0, aeron_mpsc_rb_size(conductor.command_rb));
}

TEST_F(NativeDriverTimeoutTest, runningHandlerCompletesItsFailureAfterTheCallersDeadline)
{
    initConductor(1000, 1);
    ASSERT_TRUE(conductor_initialized);
    ASSERT_EQ(0u, conductor.close_handlers.length);
    ASSERT_EQ(0u, conductor.close_handlers.capacity);
    conductor.invoker_mode = false;
    int result = -2;
    int caller_error = 0;
    int owner_work_count = 0;
    bool processed = false;
    HandlerLifecycleThreads threads(conductor);
    conductor.error_handler = [](void *clientd, int, const char *)
    {
        auto *threads = static_cast<HandlerLifecycleThreads *>(clientd);
        threads->callback_error = aeron_errcode();
        threads->entered.store(true, std::memory_order_release);
        const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (!threads->release.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    };
    conductor.error_handler_clientd = &threads;
    threads.caller = std::thread([&]
    {
        aeron_client_handler_cmd_t command{};
        command.type = AERON_CLIENT_HANDLER_ADD_CLOSE_HANDLER;
        command.handler.on_close_handler = [](void *) {};
        result = aeron_client_conductor_async_handler(&conductor, &command);
        caller_error = aeron_errcode();
        processed = command.processed;
        threads.caller_returned.store(true, std::memory_order_release);
    });
    threads.owner = std::thread([&]
    {
        if (waitForHandlerCommand(conductor, threads.caller_returned))
        {
            AllocationReset reset;
            // Fault injection is thread local: the caller's owned-command allocation has already succeeded.
            aeron_alloc_fail_after(0);
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            do
            {
                owner_work_count += aeron_client_conductor_do_work(&conductor);
                if (threads.entered.load(std::memory_order_acquire) ||
                    threads.caller_returned.load(std::memory_order_acquire))
                {
                    break;
                }
                // The queue tail can become visible before its record is committed.
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            while (std::chrono::steady_clock::now() < until);
        }
    });
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (!threads.entered.load(std::memory_order_acquire) && std::chrono::steady_clock::now() < until)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    const bool entered = threads.entered.load(std::memory_order_acquire);
    EXPECT_TRUE(entered);
    if (entered)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(1200));
        EXPECT_FALSE(threads.caller_returned.load(std::memory_order_acquire));
    }
    threads.join();
    EXPECT_GE(owner_work_count, 1);
    EXPECT_EQ(ENOMEM, threads.callback_error);
    EXPECT_EQ(-1, result);
    EXPECT_EQ(EIO, caller_error);
    EXPECT_TRUE(processed);
    EXPECT_EQ(0u, conductor.close_handlers.length);
    EXPECT_EQ(0, aeron_mpsc_rb_size(conductor.command_rb));
}

TEST_F(NativeDriverTimeoutTest, rejectUsesTheRetainedImagesConductorWithoutDereferencingItsDetachedParent)
{
    initConductor(1, 1);
    ASSERT_TRUE(conductor_initialized);
    auto *parent = new aeron_subscription_t{};
    parent->conductor = &conductor;
    int64_t position = 64;
    aeron_image_t image{};
    image.subscription = parent;
    image.conductor = &conductor;
    image.subscriber_position = &position;
    image.key.correlation_id = 42;
    delete parent;
    // Models a retained image after a concurrent subscription close, with its old pointer already loaded.
    EXPECT_EQ(0, aeron_image_reject(&image, "review regression"));
}

TEST_F(NativeDriverTimeoutTest, rejectRemainsSafeWhileTheConductorClosesAndDetachesTheImage)
{
    initConductor(1, 1);
    ASSERT_TRUE(conductor_initialized);
    int64_t position = 64;
    aeron_image_t image{};
    image.conductor = &conductor;
    image.subscriber_position = &position;
    image.subscription = reinterpret_cast<aeron_subscription_t *>(1);
    aeron_logbuffer_metadata_t metadata{};
    metadata.end_of_stream_position = 128;
    image.metadata = &metadata;
    std::thread closer([&]
    {
        aeron_image_close(&image);
        image.subscription = nullptr;
    });
    const int result = aeron_image_reject(&image, "review race");
    closer.join();
    EXPECT_TRUE(0 == result || -1 == result);
    EXPECT_EQ(-1, aeron_image_reject(&image, "closed"));
    EXPECT_EQ(EINVAL, aeron_errcode());
}

TEST_F(NativeDriverTimeoutTest, conductorTimesOutStrictlyAfterWrappedDeadline)
{
    initConductor(10, INT64_MAX - 5);
    ASSERT_TRUE(conductor_initialized);
    driver_timeout_epoch_ms = INT64_MIN + 4;
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_FALSE(conductor.is_terminating);
    EXPECT_EQ(0, error_code);
    driver_timeout_nano_ns = 2;
    driver_timeout_epoch_ms = INT64_MIN + 5;
    // do_work reports work count; timeout failure is delivered through the error handler.
    EXPECT_EQ(0, aeron_client_conductor_do_work(&conductor));
    EXPECT_TRUE(conductor.is_terminating);
    EXPECT_EQ(AERON_CLIENT_ERROR_DRIVER_TIMEOUT, error_code);
    EXPECT_NE(std::string::npos, error_message.find("age=11ms > timeout=10ms"));
}

TEST_F(NativeDriverTimeoutTest, conductorIgnoresBackwardCustomEpoch)
{
    initConductor(INT64_MAX, -10);
    ASSERT_TRUE(conductor_initialized);
    driver_timeout_epoch_ms = -20;
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_FALSE(conductor.is_terminating);
    EXPECT_EQ(0, error_code);
}

TEST_F(NativeDriverTimeoutTest, nanoServiceAndKeepaliveIntervalsDoNotOverflowNearTheSignedBoundary)
{
    initConductor(1, 1);
    ASSERT_TRUE(conductor_initialized);
    driver_timeout_nano_ns = INT64_MAX - 5;
    conductor.time_of_last_service_ns = INT64_MAX - 6;
    conductor.time_of_last_keepalive_ns = INT64_MAX - 6;
    conductor.inter_service_timeout_ns = 100;
    conductor.keepalive_interval_ns = 10;
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_FALSE(conductor.is_terminating);
    EXPECT_EQ(0, error_code);
}

TEST_F(NativeDriverTimeoutTest, nanoKeepaliveChecksRetainTheirStrictBoundaryAcrossWrap)
{
    initConductor(1, 1);
    ASSERT_TRUE(conductor_initialized);
    conductor.time_of_last_service_ns = INT64_MAX - 5;
    conductor.time_of_last_keepalive_ns = INT64_MAX - 5;
    conductor.inter_service_timeout_ns = 20;
    conductor.keepalive_interval_ns = 10;
    const size_t reads = driver_timeout_epoch_reads;
    driver_timeout_nano_ns = INT64_MIN + 4;
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_EQ(reads, driver_timeout_epoch_reads);
    driver_timeout_nano_ns = INT64_MIN + 5;
    EXPECT_GE(aeron_client_conductor_do_work(&conductor), 0);
    EXPECT_EQ(reads + 1, driver_timeout_epoch_reads);
    EXPECT_FALSE(conductor.is_terminating);
}

TEST(NativeFailureTest, constructorsReleaseEveryPartialAllocation)
{
    AllocationReset reset;
    for (int stage = 0; stage < 3; ++stage)
    {
        aeron_image_fragment_assembler_t *assembler = nullptr;
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_image_fragment_assembler_create(&assembler, nullptr, nullptr));
        EXPECT_EQ(nullptr, assembler);
        aeron_controlled_fragment_assembler_t *controlled = nullptr;
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_controlled_fragment_assembler_create(&controlled, nullptr, nullptr));
        EXPECT_EQ(nullptr, controlled);
    }
}

TEST(NativeFailureTest, failedGrowthPreservesBufferAndRetry)
{
    AllocationReset reset;
    aeron_buffer_builder_t *builder = nullptr;
    ASSERT_EQ(0, aeron_buffer_builder_create(&builder));
    std::array<uint8_t, 4096> data{};
    data.fill(42);
    ASSERT_EQ(0, aeron_buffer_builder_append(builder, data.data(), data.size()));
    auto previous = builder->buffer;
    aeron_alloc_fail_after(0);
    EXPECT_EQ(-1, aeron_buffer_builder_append(builder, data.data(), data.size()));
    EXPECT_EQ(previous, builder->buffer);
    EXPECT_EQ(data.size(), builder->limit);
    EXPECT_EQ(0, std::memcmp(data.data(), builder->buffer, data.size()));
    EXPECT_EQ(0, aeron_buffer_builder_append(builder, data.data(), data.size()));
    EXPECT_EQ(data.size() * 2, builder->limit);
    aeron_buffer_builder_delete(builder);
}

TEST(NativeFailureTest, failedRehashDoesNotInsertOrPublishCapacity)
{
    AllocationReset reset;
    for (int stage = 0; stage < 2; ++stage)
    {
        aeron_int64_to_ptr_hash_map_t map{};
        ASSERT_EQ(0, aeron_int64_to_ptr_hash_map_init(&map, 8, 0.5f));
        int value = 1;
        for (int i = 0; i < 4; ++i) { ASSERT_EQ(0, aeron_int64_to_ptr_hash_map_put(&map, i, &value)); }
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_int64_to_ptr_hash_map_put(&map, 4, &value));
        EXPECT_EQ(8u, map.capacity);
        EXPECT_EQ(4u, map.resize_threshold);
        EXPECT_EQ(4u, map.size);
        EXPECT_EQ(nullptr, aeron_int64_to_ptr_hash_map_get(&map, 4));
        EXPECT_EQ(nullptr, aeron_int64_to_ptr_hash_map_get(&map, 100));
        for (int i = 4; i < 32; ++i) { EXPECT_EQ(0, aeron_int64_to_ptr_hash_map_put(&map, i, &value)); }
        EXPECT_EQ(&value, aeron_int64_to_ptr_hash_map_remove(&map, 4));
        aeron_int64_to_ptr_hash_map_delete(&map);
    }
}

TEST(NativeFailureTest, exactSizeMalformedDurationsAreRejected)
{
    for (const char *text : {"5m", "5u", "5n", "5mx", "5msfoo"})
    {
        auto bytes = new char[std::strlen(text) + 1];
        std::strcpy(bytes, text);
        uint64_t value = 0;
        EXPECT_EQ(-1, aeron_parse_duration_ns(bytes, &value));
        delete[] bytes;
    }
    uint64_t value = 0;
    for (const char *text : {"5ms", "5mS", "5Ms", "5MS"})
    {
        EXPECT_EQ(0, aeron_parse_duration_ns(text, &value));
        EXPECT_EQ(5000000u, value);
    }
}

TEST(NativeFailureTest, uriBuilderPropagatesAllocationFailures)
{
    AllocationReset reset;
    for (int stage = 0; stage < 6; ++stage)
    {
        aeron_uri_string_builder_t builder{};
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_uri_string_builder_init_on_string(&builder, "aeron:udp?endpoint=localhost:10000|alias=test"));
        aeron_uri_string_builder_close(&builder);
    }
}

TEST(NativeFailureTest, cncRejectsCounterGeometryAndNegativeRegions)
{
    alignas(64) std::array<uint8_t, 8192> bytes{};
    aeron_mapped_file_t file{};
    file.addr = bytes.data(); file.length = bytes.size();
    auto meta = reinterpret_cast<aeron_cnc_metadata_t *>(bytes.data());
    meta->to_driver_buffer_length = 1024 + AERON_RB_TRAILER_LENGTH;
    meta->to_clients_buffer_length = 1024 + AERON_BROADCAST_BUFFER_TRAILER_LENGTH;
    meta->counter_values_buffer_length = 4096;
    EXPECT_FALSE(aeron_cnc_is_file_length_sufficient(&file));
    meta->counter_values_buffer_length = AERON_COUNTER_VALUE_LENGTH;
    meta->counter_metadata_buffer_length = AERON_COUNTER_METADATA_LENGTH;
    EXPECT_TRUE(aeron_cnc_is_file_length_sufficient(&file));
    meta->error_log_buffer_length = 5;
    EXPECT_TRUE(aeron_cnc_is_file_length_sufficient(&file));
    meta->error_log_buffer_length = 0;
    meta->counter_values_buffer_length = AERON_COUNTER_VALUE_LENGTH + 8;
    EXPECT_TRUE(aeron_cnc_is_file_length_sufficient(&file));
    meta->counter_values_buffer_length = AERON_COUNTER_VALUE_LENGTH + 2;
    EXPECT_FALSE(aeron_cnc_is_file_length_sufficient(&file));
    meta->counter_values_buffer_length = AERON_COUNTER_VALUE_LENGTH;
    meta->to_driver_buffer_length = -8;
    meta->to_clients_buffer_length = 8;
    EXPECT_FALSE(aeron_cnc_is_file_length_sufficient(&file));
}

TEST(NativeFailureTest, errorLogRejectsShortAndNegativeButClampsOversizedPrefix)
{
    alignas(64) std::array<uint8_t, 128> bytes{};
    auto entry = reinterpret_cast<aeron_error_log_entry_t *>(bytes.data());
    size_t observed = 0;
    auto reader = [](int32_t, int64_t, int64_t, const char *, size_t length, void *clientd)
    { *static_cast<size_t *>(clientd) = length; };
    for (int32_t length : {-1, 1, static_cast<int32_t>(AERON_ERROR_LOG_HEADER_LENGTH - 1)})
    {
        entry->length = length;
        EXPECT_EQ(0u, aeron_error_log_read(bytes.data(), bytes.size(), reader, &observed, 0));
    }
    EXPECT_EQ(0u, aeron_error_log_read(bytes.data(), 3, reader, &observed, 0));
    entry->length = INT32_MAX;
    EXPECT_EQ(1u, aeron_error_log_read(bytes.data(), bytes.size(), reader, &observed, 0));
    EXPECT_EQ(bytes.size() - AERON_ERROR_LOG_HEADER_LENGTH, observed);
}

TEST(NativeFailureTest, lossReaderIncludesChannelPaddingAndRejectsMalformedTail)
{
    alignas(64) std::array<uint8_t, 512> bytes{};
    aeron_loss_reporter_t reporter{};
    ASSERT_EQ(0, aeron_loss_reporter_init(&reporter, bytes.data(), bytes.size()));
    const char *source = "123456789012345";
    ASSERT_EQ(0, aeron_loss_reporter_create_entry(&reporter, 1, 2, 3, 4, "x", 1, source, 15));
    ASSERT_EQ(128, aeron_loss_reporter_create_entry(&reporter, 5, 6, 7, 8, "y", 1, source, 15));
    int count = 0;
    auto reader = [](void *clientd, int64_t, int64_t, int64_t, int64_t, int32_t, int32_t,
        const char *channel, int32_t channel_length, const char *source_text, int32_t source_length)
    {
        int *count = static_cast<int *>(clientd);
        EXPECT_EQ(1, channel_length); EXPECT_EQ(15, source_length);
        EXPECT_EQ(*count == 0 ? 'x' : 'y', channel[0]);
        EXPECT_EQ(0, std::memcmp("123456789012345", source_text, 15));
        ++*count;
    };
    EXPECT_EQ(2u, aeron_loss_reporter_read(bytes.data(), bytes.size(), reader, &count));
    EXPECT_EQ(2, count);
    int32_t invalid = -1;
    std::memcpy(bytes.data() + sizeof(aeron_loss_reporter_entry_t), &invalid, sizeof(invalid));
    count = 0;
    EXPECT_EQ(0u, aeron_loss_reporter_read(bytes.data(), bytes.size(), reader, &count));
    EXPECT_EQ(0u, aeron_loss_reporter_read(bytes.data(), 3, reader, &count));
}

TEST(NativeFailureTest, controlledAssemblersAbortAndRetryEachFragmentWithoutCorruptingState)
{
    AllocationReset reset;
    for (bool image_only : {true, false})
    {
        struct Observation { int calls = 0; size_t expected = 9000; } observation;
        auto delegate = [](void *clientd, const uint8_t *buffer, size_t length, aeron_header_t *)
        {
            auto observed = static_cast<Observation *>(clientd);
            EXPECT_EQ(observed->expected, length);
            for (size_t i = 0; i < length; ++i) { EXPECT_EQ(17, buffer[i]); }
            ++observed->calls;
            return AERON_ACTION_CONTINUE;
        };
        aeron_image_controlled_fragment_assembler_t *image = nullptr;
        aeron_controlled_fragment_assembler_t *multi = nullptr;
        if (image_only) { ASSERT_EQ(0, aeron_image_controlled_fragment_assembler_create(&image, delegate, &observation)); }
        else { ASSERT_EQ(0, aeron_controlled_fragment_assembler_create(&multi, delegate, &observation)); }
        std::array<uint8_t, 3000> payload{};
        payload.fill(17);
        aeron_data_header_t frame{};
        frame.frame_header.frame_length = 3032;
        frame.frame_header.type = AERON_HDR_TYPE_DATA;
        frame.frame_header.flags = AERON_DATA_HEADER_BEGIN_FLAG;
        frame.session_id = 9;
        aeron_header_t header{};
        header.frame = &frame;
        header.position_bits_to_shift = 16;
        auto handle = [&]()
        {
            return image_only ? aeron_image_controlled_fragment_assembler_handler(image, payload.data(), payload.size(), &header) :
                aeron_controlled_fragment_assembler_handler(multi, payload.data(), payload.size(), &header);
        };
        aeron_alloc_fail_after(0);
        EXPECT_EQ(AERON_ACTION_ABORT, handle());
        EXPECT_EQ(0, observation.calls);
        EXPECT_EQ(AERON_ACTION_CONTINUE, handle());
        frame.term_offset = 3040;
        frame.frame_header.flags = 0;
        aeron_alloc_fail_after(0);
        EXPECT_EQ(AERON_ACTION_ABORT, handle());
        EXPECT_EQ(0, observation.calls);
        EXPECT_EQ(AERON_ACTION_CONTINUE, handle());
        frame.term_offset = 6080;
        frame.frame_header.flags = AERON_DATA_HEADER_END_FLAG;
        aeron_alloc_fail_after(0);
        EXPECT_EQ(AERON_ACTION_ABORT, handle());
        EXPECT_EQ(0, observation.calls);
        EXPECT_EQ(AERON_ACTION_CONTINUE, handle());
        EXPECT_EQ(1, observation.calls);
        observation.expected = 6000;
        frame.term_offset = 0;
        frame.frame_header.flags = AERON_DATA_HEADER_BEGIN_FLAG;
        EXPECT_EQ(AERON_ACTION_CONTINUE, handle());
        frame.term_offset = 3040;
        frame.frame_header.flags = AERON_DATA_HEADER_END_FLAG;
        EXPECT_EQ(AERON_ACTION_CONTINUE, handle());
        EXPECT_EQ(2, observation.calls);
        aeron_image_controlled_fragment_assembler_delete(image);
        aeron_controlled_fragment_assembler_delete(multi);
    }
}

TEST(NativeFailureTest, errorLogFailedDescriptionPreservesPublishedStateAndRetry)
{
    AllocationReset reset;
    alignas(64) std::array<uint8_t, 4096> bytes{};
    aeron_distinct_error_log_t log{};
    ASSERT_EQ(0, aeron_distinct_error_log_init(&log, bytes.data(), bytes.size(), []() -> int64_t { return 7; }));
    ASSERT_EQ(0, aeron_distinct_error_log_record(&log, 1, "first"));
    auto old_list = log.observation_list;
    auto old_offset = log.next_offset;
    for (int stage : {0, 1})
    {
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_distinct_error_log_record(&log, 2, "second"));
        EXPECT_EQ(old_list, log.observation_list);
        EXPECT_EQ(old_offset, log.next_offset);
        EXPECT_EQ(1u, aeron_distinct_error_log_num_observations(&log));
        EXPECT_EQ(0, aeron_distinct_error_log_record(&log, 1, "first"));
    }
    EXPECT_EQ(0, aeron_distinct_error_log_record(&log, 2, "second"));
    EXPECT_EQ(2u, aeron_distinct_error_log_num_observations(&log));
    size_t seen = 0;
    auto reader = [](int32_t count, int64_t, int64_t, const char *description, size_t length, void *clientd)
    {
        auto observed = static_cast<size_t *>(clientd);
        EXPECT_EQ(*observed == 0 ? 3 : 1, count);
        EXPECT_EQ(*observed == 0 ? "first" : "second", std::string(description, length));
        ++*observed;
    };
    EXPECT_EQ(2u, aeron_error_log_read(bytes.data(), bytes.size(), reader, &seen, 0));
    EXPECT_EQ(2u, seen);
    aeron_distinct_error_log_close(&log);
}

TEST(NativeFailureTest, errorLogTreatsAPrefixExtensionAsADistinctObservation)
{
    alignas(64) std::array<uint8_t, 4096> bytes{};
    aeron_distinct_error_log_t log{};
    ASSERT_EQ(0, aeron_distinct_error_log_init(&log, bytes.data(), bytes.size(), []() -> int64_t { return 7; }));
    for (const char *description : {"abc", "abcdef", "abc", "abcdef", "ab"})
    {
        ASSERT_EQ(0, aeron_distinct_error_log_record(&log, 1, description));
    }
    EXPECT_EQ(3u, aeron_distinct_error_log_num_observations(&log));
    std::vector<std::pair<std::string, int32_t>> seen;
    auto reader = [](int32_t count, int64_t, int64_t, const char *description, size_t length, void *clientd)
    {
        static_cast<std::vector<std::pair<std::string, int32_t>> *>(clientd)->emplace_back(
            std::string(description, length), count);
    };
    EXPECT_EQ(3u, aeron_error_log_read(bytes.data(), bytes.size(), reader, &seen, 0));
    ASSERT_EQ(3u, seen.size());
    EXPECT_EQ("abc", seen[0].first);
    EXPECT_EQ(2, seen[0].second);
    EXPECT_EQ("abcdef", seen[1].first);
    EXPECT_EQ(2, seen[1].second);
    EXPECT_EQ("ab", seen[2].first);
    EXPECT_EQ(1, seen[2].second);
    aeron_distinct_error_log_close(&log);
}

TEST(NativeFailureTest, uriPrintingReportsTruncationWithinEveryCapacity)
{
    for (const char *uri : {"long-prefix:aeron:udp?endpoint=localhost:10000|alias=test", "aeron:long-media?alias=test", "aeron:udp?param1=value1|param2=value2"})
    {
        aeron_uri_string_builder_t builder{};
        ASSERT_EQ(0, aeron_uri_string_builder_init_on_string(&builder, uri));
        std::array<char, 256> full{};
        ASSERT_EQ(0, aeron_uri_string_builder_sprint(&builder, full.data(), full.size()));
        for (size_t capacity = 1; capacity <= std::strlen(full.data()) + 1; ++capacity)
        {
            std::array<char, 320> guarded;
            guarded.fill('X');
            char *output = guarded.data() + 16;
            const bool fits = capacity == std::strlen(full.data()) + 1;
            EXPECT_EQ(fits ? 0 : -1, aeron_uri_string_builder_sprint(&builder, output, capacity));
            if (!fits) { EXPECT_EQ(ENOSPC, aeron_errcode()); }
            EXPECT_EQ(std::string(full.data()).substr(0, capacity - 1), std::string(output));
            for (size_t i = 0; i < 16; ++i) { EXPECT_EQ('X', guarded[i]); }
            for (size_t i = 16 + capacity; i < guarded.size(); ++i) { EXPECT_EQ('X', guarded[i]); }
        }
        char unchanged = 'X';
        EXPECT_EQ(-1, aeron_uri_string_builder_sprint(&builder, &unchanged, 0));
        EXPECT_EQ('X', unchanged);
        EXPECT_EQ(-1, aeron_uri_string_builder_sprint(&builder, nullptr, 1));
        EXPECT_EQ(-1, aeron_uri_string_builder_sprint(nullptr, &unchanged, 1));
        aeron_uri_string_builder_close(&builder);
        EXPECT_EQ(-1, aeron_uri_string_builder_sprint(&builder, &unchanged, 1));
    }
}

TEST(NativeFailureTest, interfaceSplitRejectsReversedOrEmptyExtents)
{
    for (const char *text : {"127.0.0.1/24:5", "127.0.0.1:/24", "127.0.0.1/", "[]", "[", "[::1", "::1]", "x[::1]", "[::1]/64:5", "[::1]suffix", "[%scope]"})
    {
        aeron_parsed_interface_t parsed{};
        EXPECT_EQ(-1, aeron_interface_split(text, &parsed)) << text;
    }
    aeron_parsed_interface_t parsed{};
    EXPECT_EQ(-1, aeron_interface_split("127.0.0.1", nullptr));
    struct Case { const char *input; const char *host; const char *port; const char *prefix; int version; };
    for (const auto &test : {
        Case{"127.0.0.1", "127.0.0.1", "", "", 4},
        Case{":123", "", "123", "", 4},
        Case{":123/24", "", "123", "24", 4},
        Case{"/24", "", "", "24", 4},
        Case{"127.0.0.1:1234/24", "127.0.0.1", "1234", "24", 4},
        Case{"127.0.0.1/24", "127.0.0.1", "", "24", 4},
        Case{"[::1]", "::1", "", "", 6},
        Case{"[::1]:1234/64", "::1", "1234", "64", 6},
        Case{"[fe80::1%eth0]:1234/64", "fe80::1", "1234", "64", 6}})
    {
        ASSERT_EQ(0, aeron_interface_split(test.input, &parsed)) << test.input;
        EXPECT_STREQ(test.host, parsed.host); EXPECT_STREQ(test.port, parsed.port);
        EXPECT_STREQ(test.prefix, parsed.prefix); EXPECT_EQ(test.version, parsed.ip_version_hint);
    }
}

TEST(NativeFailureTest, arrayMapFailedInitAndRehashPreserveOwnershipAndRetry)
{
    AllocationReset reset;
    for (int stage : {0, 1})
    {
        aeron_array_to_ptr_hash_map_t map{};
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_array_to_ptr_hash_map_init(&map, 8, 0.5f));
        EXPECT_EQ(nullptr, map.keys); EXPECT_EQ(nullptr, map.values);
        aeron_array_to_ptr_hash_map_delete(&map);
        ASSERT_EQ(0, aeron_array_to_ptr_hash_map_init(&map, 8, 0.5f));
        std::array<uint8_t, 5> keys{1, 2, 3, 4, 5};
        int first = 1, replacement = 2;
        for (int i = 0; i < 4; ++i) { ASSERT_EQ(0, aeron_array_to_ptr_hash_map_put(&map, &keys[i], 1, &first)); }
        auto old_keys = map.keys; auto old_values = map.values;
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_array_to_ptr_hash_map_put(&map, &keys[4], 1, &first));
        EXPECT_EQ(old_keys, map.keys); EXPECT_EQ(old_values, map.values);
        EXPECT_EQ(8u, map.capacity); EXPECT_EQ(4u, map.resize_threshold); EXPECT_EQ(4u, map.size);
        EXPECT_EQ(nullptr, aeron_array_to_ptr_hash_map_get(&map, &keys[4], 1));
        for (int i = 0; i < 4; ++i) { EXPECT_EQ(&first, aeron_array_to_ptr_hash_map_get(&map, &keys[i], 1)); }
        EXPECT_EQ(0, aeron_array_to_ptr_hash_map_put(&map, &keys[0], 1, &replacement));
        EXPECT_EQ(4u, map.size);
        EXPECT_EQ(&replacement, aeron_array_to_ptr_hash_map_get(&map, &keys[0], 1));
        EXPECT_EQ(0, aeron_array_to_ptr_hash_map_put(&map, &keys[4], 1, &first));
        EXPECT_EQ(16u, map.capacity); EXPECT_EQ(5u, map.size);
        EXPECT_EQ(&first, aeron_array_to_ptr_hash_map_remove(&map, &keys[4], 1));
        EXPECT_EQ(&replacement, aeron_array_to_ptr_hash_map_get(&map, &keys[0], 1));
        aeron_array_to_ptr_hash_map_delete(&map);
    }
    aeron_array_to_ptr_hash_map_t map{};
    EXPECT_EQ(-1, aeron_array_to_ptr_hash_map_init(&map, SIZE_MAX, 0.5f));
    aeron_array_to_ptr_hash_map_delete(&map);
}

TEST(NativeFailureTest, reallocFailureConsumesOwnershipAndResetsForRetry)
{
    AllocationReset reset;
    for (bool existing : {false, true})
    {
        void *buffer = nullptr;
        if (existing) { ASSERT_EQ(0, aeron_alloc(&buffer, 16)); }
        aeron_alloc_fail_after(0);
        EXPECT_EQ(-1, aeron_reallocf(&buffer, 32));
        EXPECT_EQ(nullptr, buffer);
        EXPECT_EQ(ENOMEM, aeron_errcode());
        ASSERT_EQ(0, aeron_reallocf(&buffer, 32));
        ASSERT_NE(nullptr, buffer);
        std::memset(buffer, 42, 32);
        EXPECT_EQ(0, aeron_reallocf(&buffer, 64));
        ASSERT_NE(nullptr, buffer);
        for (size_t i = 0; i < 32; ++i) { EXPECT_EQ(42, static_cast<uint8_t *>(buffer)[i]); }
        aeron_free(buffer);
    }
}

TEST(NativeFailureTest, nonzeroReallocSharesAllocationCountdownButZeroSizeDoesNotConsumeIt)
{
    AllocationReset reset;
    void *buffer = nullptr;
    aeron_alloc_fail_after(1);
    ASSERT_EQ(0, aeron_alloc(&buffer, 16));
    EXPECT_EQ(-1, aeron_reallocf(&buffer, 32));
    EXPECT_EQ(nullptr, buffer);
    ASSERT_EQ(0, aeron_alloc(&buffer, 16));
    aeron_alloc_fail_after(0);
    EXPECT_EQ(0, aeron_reallocf(&buffer, 0));
    EXPECT_EQ(nullptr, buffer);
    EXPECT_EQ(-1, aeron_alloc(&buffer, 16));
    EXPECT_EQ(nullptr, buffer);
    aeron_alloc_fail_after(1);
    EXPECT_EQ(0, aeron_reallocf(&buffer, 0));
    ASSERT_EQ(0, aeron_reallocf(&buffer, 16));
    void *other = nullptr;
    EXPECT_EQ(-1, aeron_alloc(&other, 16));
    EXPECT_EQ(nullptr, other);
    aeron_free(buffer);
}

struct ArchiveAbandonFixture
{
    alignas(64) std::array<uint8_t, 1024 + AERON_RB_TRAILER_LENGTH> commands{};
    alignas(64) std::array<uint8_t, 1024 + AERON_RB_TRAILER_LENGTH> driver{};
    aeron_mpsc_rb_t command_rb{};
    aeron_client_conductor_t conductor{};
    size_t removals = 0;
    int64_t removed_id = -1;

    ArchiveAbandonFixture()
    {
        EXPECT_EQ(0, aeron_mpsc_rb_init(&command_rb, commands.data(), commands.size()));
        EXPECT_EQ(0, aeron_mpsc_rb_init(&conductor.to_driver_buffer, driver.data(), driver.size()));
        EXPECT_EQ(0, aeron_int64_to_ptr_hash_map_init(&conductor.resource_by_id_map, 16, 0.5f));
        EXPECT_EQ(0, aeron_int64_to_ptr_hash_map_init(&conductor.log_buffer_by_id_map, 16, 0.5f));
        EXPECT_EQ(0, aeron_array_to_ptr_hash_map_init(&conductor.image_by_key_map, 16, 0.5f));
        conductor.command_rb = &command_rb;
        conductor.nano_clock = []() -> int64_t { return 0; };
        conductor.driver_timeout_ns = 1000000;
        conductor.error_handler = [](void *, int, const char *) {};
    }

    ~ArchiveAbandonFixture()
    {
        aeron_alloc_fail_after(-1);
        drainDriver();
        aeron_client_conductor_on_close(&conductor);
    }

    aeron_client_registering_resource_t *add(bool exclusive = false)
    {
        aeron_client_registering_resource_t *owner = nullptr;
        const int result = exclusive ?
            aeron_client_conductor_async_add_exclusive_publication(&owner, &conductor, "aeron:ipc", 42) :
            aeron_client_conductor_async_add_subscription(
                &owner, &conductor, "aeron:ipc", 42, nullptr, nullptr, nullptr, nullptr);
        EXPECT_EQ(0, result) << aeron_errmsg();
        return owner;
    }

    void processCommands()
    {
        aeron_mpsc_rb_read(&command_rb,
            [](int32_t type, const void *payload, size_t, void *clientd)
            {
                auto *fixture = static_cast<ArchiveAbandonFixture *>(clientd);
                auto *command = 1 == type ?
                    reinterpret_cast<aeron_client_command_base_t *>(*static_cast<const uintptr_t *>(payload)) :
                    const_cast<aeron_client_command_base_t *>(static_cast<const aeron_client_command_base_t *>(payload));
                command->func(&fixture->conductor, command);
            }, this, SIZE_MAX);
    }

    void drainDriver()
    {
        aeron_mpsc_rb_read(&conductor.to_driver_buffer,
            [](int32_t type, const void *payload, size_t, void *clientd)
            {
                auto *fixture = static_cast<ArchiveAbandonFixture *>(clientd);
                if (AERON_COMMAND_REMOVE_SUBSCRIPTION == type || AERON_COMMAND_REMOVE_PUBLICATION == type)
                {
                    ++fixture->removals;
                    fixture->removed_id = static_cast<const aeron_remove_subscription_command_t *>(payload)->registration_id;
                }
            }, this, SIZE_MAX);
    }

    void fillDriver()
    {
        std::array<uint8_t, sizeof(aeron_remove_subscription_command_t)> padding{};
        for (int i = 0; i < 64; ++i)
        {
            if (AERON_RB_SUCCESS != aeron_mpsc_rb_write(&conductor.to_driver_buffer, 999, padding.data(), padding.size()))
            {
                return;
            }
        }
        FAIL() << "driver ring did not fill";
    }

    void fillCommands()
    {
        aeron_client_remove_resource_cmd_t noop{};
        noop.command_base.func = [](void *, void *) { return 0; };
        for (int i = 0; i < 64; ++i)
        {
            if (AERON_RB_SUCCESS != aeron_mpsc_rb_write(&command_rb, 2, &noop, sizeof(noop)))
            {
                return;
            }
        }
        FAIL() << "conductor ring did not fill";
    }
};

TEST(NativeFailureTest, archiveAbandonBypassesFullCommandQueueAndPreservesOriginalError)
{
    for (bool exclusive : {false, true})
    {
        ArchiveAbandonFixture fixture;
        auto *owner = fixture.add(exclusive);
        ASSERT_NE(nullptr, owner);
        fixture.fillCommands();
        AERON_SET_ERR(ENOMEM, "%s", "archive init primary failure");
        const std::string original = aeron_errmsg();
        aeron_client_conductor_archive_abandon_resource(owner);
        EXPECT_EQ(ENOMEM, aeron_errcode());
        EXPECT_EQ(original, aeron_errmsg());
        fixture.processCommands();
        EXPECT_EQ(0u, fixture.conductor.registering_resources.length);
        EXPECT_EQ(nullptr, fixture.conductor.unlisted_resources);
        EXPECT_EQ(0, aeron_mpsc_rb_size(&fixture.conductor.to_driver_buffer));
        EXPECT_EQ(0u, fixture.removals);
    }
}

TEST(NativeFailureTest, archiveAbandonRetainsAwaitingOwnerUntilDriverRemoveCanBeSent)
{
    for (bool exclusive : {false, true})
    {
        ArchiveAbandonFixture fixture;
        auto *owner = fixture.add(exclusive);
        ASSERT_NE(nullptr, owner);
        const int64_t id = owner->registration_id;
        fixture.processCommands();
        ASSERT_EQ(1u, fixture.conductor.registering_resources.length);
        ASSERT_TRUE(owner->driver_command_sent);
        fixture.drainDriver();
        fixture.fillDriver();
        aeron_client_conductor_archive_abandon_resource(owner);
        EXPECT_EQ(0, aeron_client_conductor_test_reap_archive_abandoned(&fixture.conductor));
        ASSERT_EQ(1u, fixture.conductor.registering_resources.length);
        EXPECT_EQ(owner, fixture.conductor.registering_resources.array[0].resource);
        fixture.drainDriver();
        EXPECT_EQ(0u, fixture.removals);
        EXPECT_EQ(1, aeron_client_conductor_test_reap_archive_abandoned(&fixture.conductor));
        EXPECT_EQ(0u, fixture.conductor.registering_resources.length);
        fixture.drainDriver();
        EXPECT_EQ(1u, fixture.removals);
        EXPECT_EQ(id, fixture.removed_id);
        EXPECT_EQ(0, aeron_client_conductor_test_reap_archive_abandoned(&fixture.conductor));
        fixture.drainDriver();
        EXPECT_EQ(1u, fixture.removals);
    }
}

TEST(NativeFailureTest, archiveAbandonOwnsRegistrationArrayAllocationFailuresAndPolledErrors)
{
    AllocationReset reset;
    for (bool exclusive : {false, true})
    {
        for (bool abandon : {false, true})
        {
            ArchiveAbandonFixture fixture;
            auto *owner = fixture.add(exclusive);
            ASSERT_NE(nullptr, owner);
            aeron_alloc_fail_after(0);
            fixture.processCommands();
            aeron_alloc_fail_after(-1);
            ASSERT_EQ(0u, fixture.conductor.registering_resources.length);
            ASSERT_EQ(owner, fixture.conductor.unlisted_resources);
            ASSERT_FALSE(owner->driver_command_sent);
            if (abandon)
            {
                aeron_client_conductor_archive_abandon_resource(owner);
            }
            else
            {
                void *resource = nullptr;
                EXPECT_EQ(-1, aeron_client_conductor_async_resource_poll(&resource, owner->type, owner));
                EXPECT_EQ(nullptr, resource);
            }
            EXPECT_EQ(1, aeron_client_conductor_test_reap_archive_abandoned(&fixture.conductor));
            EXPECT_EQ(nullptr, fixture.conductor.unlisted_resources);
            EXPECT_EQ(0, aeron_mpsc_rb_size(&fixture.conductor.to_driver_buffer));
        }
    }
}

TEST(NativeFailureTest, archiveAbandonRetainsRegisteredMapUntilRemoveAndClosesExactlyOnce)
{
    size_t closed = 0;
    ArchiveAbandonFixture fixture;
    auto *owner = fixture.add();
    ASSERT_NE(nullptr, owner);
    fixture.processCommands();
    fixture.drainDriver();
    char *channel = nullptr;
    ASSERT_EQ(0, aeron_alloc(reinterpret_cast<void **>(&channel), 10));
    std::strcpy(channel, "aeron:ipc");
    aeron_subscription_t *subscription = nullptr;
    ASSERT_EQ(0, aeron_subscription_create(&subscription, &fixture.conductor, channel, 42,
        owner->registration_id, -1, nullptr, nullptr, nullptr, nullptr, nullptr));
    subscription->on_close_complete = [](void *clientd) { ++*static_cast<size_t *>(clientd); };
    subscription->on_close_complete_clientd = &closed;
    ASSERT_EQ(0, aeron_int64_to_ptr_hash_map_put(
        &fixture.conductor.resource_by_id_map, owner->registration_id, subscription));
    owner->resource.subscription = subscription;
    AERON_SET_RELEASE(owner->registration_status, AERON_CLIENT_REGISTRATION_STATUS_REGISTERED);
    const int64_t id = owner->registration_id;
    fixture.fillDriver();
    aeron_client_conductor_archive_abandon_resource(owner);
    EXPECT_EQ(0, aeron_client_conductor_test_reap_archive_abandoned(&fixture.conductor));
    EXPECT_EQ(subscription, aeron_int64_to_ptr_hash_map_get(&fixture.conductor.resource_by_id_map, id));
    EXPECT_EQ(0u, closed);
    fixture.drainDriver();
    EXPECT_EQ(1, aeron_client_conductor_test_reap_archive_abandoned(&fixture.conductor));
    EXPECT_EQ(nullptr, aeron_int64_to_ptr_hash_map_get(&fixture.conductor.resource_by_id_map, id));
    EXPECT_EQ(1u, closed);
    fixture.drainDriver();
    EXPECT_EQ(1u, fixture.removals);
    EXPECT_EQ(0, aeron_client_conductor_test_reap_archive_abandoned(&fixture.conductor));
    EXPECT_EQ(1u, closed);
}

TEST(NativeFailureTest, archiveAbandonShutdownOwnsListedUnlistedAndQueuedCommands)
{
    AllocationReset reset;
    ArchiveAbandonFixture fixture;
    auto *unlisted = fixture.add();
    aeron_alloc_fail_after(0);
    fixture.processCommands();
    aeron_alloc_fail_after(-1);
    ASSERT_EQ(unlisted, fixture.conductor.unlisted_resources);
    auto *listed = fixture.add(true);
    fixture.processCommands();
    ASSERT_EQ(1u, fixture.conductor.registering_resources.length);
    auto *queued = fixture.add();
    ASSERT_NE(nullptr, queued);
    aeron_client_conductor_archive_abandon_resource(unlisted);
    aeron_client_conductor_archive_abandon_resource(listed);
    aeron_client_conductor_archive_abandon_resource(queued);
    EXPECT_GT(aeron_mpsc_rb_size(&fixture.command_rb), 0);
    // The fixture destructor executes the real conductor shutdown across all three ownership sets.
}
