#include <gtest/gtest.h>
#include <unistd.h>
#include <cstdlib>
#include <cstring>
#include <array>
#include <string>
#include <vector>
extern "C"
{
#include "aeron_alloc.h"
#include "concurrent/aeron_counters_manager.h"
#include "client/aeron_archive_context.h"
#include "client/aeron_archive_client.h"
#include "client/aeron_archive_control_response_poller.h"
#include "client/aeron_archive_recording_descriptor_poller.h"
#include "client/aeron_archive_recording_subscription_descriptor_poller.h"
}
#include "EmbeddedMediaDriver.h"

struct AllocationReset { ~AllocationReset() { aeron_alloc_fail_after(-1); } };

TEST(NativeArchiveFailureTest, sessionReplayChannelRejectsEveryAllocationFailureAndCanBeRetriedInPlace)
{
    AllocationReset reset;
    for (int stage = 0; stage < 5; ++stage)
    {
        char channel[128] = "aeron:ipc";
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_archive_channel_with_session_id(channel, sizeof(channel), channel, 42)) << stage;
        EXPECT_EQ(ENOMEM, aeron_errcode()) << stage;
        EXPECT_STREQ("aeron:ipc", channel);
        aeron_alloc_fail_after(-1);
        ASSERT_EQ(0, aeron_archive_channel_with_session_id(channel, sizeof(channel), channel, 42));
        EXPECT_STREQ("aeron:ipc?session-id=42", channel);
    }
}

TEST(NativeArchiveFailureTest, pollersCleanEveryAllocationFailure)
{
    AllocationReset reset;
    for (int stage = 0; stage < 6; ++stage)
    {
        aeron_archive_control_response_poller_t *poller = nullptr;
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_archive_control_response_poller_create(&poller, nullptr, 10));
        EXPECT_EQ(nullptr, poller);
    }
    for (int stage = 0; stage < 4; ++stage)
    {
        aeron_archive_recording_descriptor_poller_t *recording = nullptr;
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_archive_recording_descriptor_poller_create(&recording, nullptr, nullptr, 1, 10));
        EXPECT_EQ(nullptr, recording);
        aeron_archive_recording_subscription_descriptor_poller_t *subscription = nullptr;
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_archive_recording_subscription_descriptor_poller_create(&subscription, nullptr, nullptr, 1, 10));
        EXPECT_EQ(nullptr, subscription);
    }
}

TEST(NativeArchiveFailureTest, failedChannelGrowthRetainsOldValueAndAllowsRetry)
{
    AllocationReset reset;
    using setter_t = int (*)(aeron_archive_context_t *, const char *);
    using getter_t = const char *(*)(aeron_archive_context_t *);
    setter_t setters[] = {aeron_archive_context_set_control_request_channel,
        aeron_archive_context_set_control_response_channel, aeron_archive_context_set_recording_events_channel};
    getter_t getters[] = {aeron_archive_context_get_control_request_channel,
        aeron_archive_context_get_control_response_channel, aeron_archive_context_get_recording_events_channel};
    for (int i = 0; i < 3; ++i)
    {
        aeron_archive_context_t *context = nullptr;
        ASSERT_EQ(0, aeron_archive_context_init(&context));
        ASSERT_EQ(0, setters[i](context, "aeron:ipc"));
        const char *original = getters[i](context);
        aeron_alloc_fail_after(0);
        EXPECT_EQ(-1, setters[i](context, "aeron:udp?endpoint=localhost:10000"));
        EXPECT_EQ(original, getters[i](context));
        EXPECT_STREQ("aeron:ipc", getters[i](context));
        EXPECT_EQ(0, setters[i](context, "aeron:udp?endpoint=localhost:10000"));
        EXPECT_STREQ("aeron:udp?endpoint=localhost:10000", getters[i](context));
        aeron_archive_context_close(context);
    }
}

TEST(NativeArchiveFailureTest, lengthDelimitedErrorDoesNotReadCanary)
{
    aeron_archive_context_t *context = nullptr;
    ASSERT_EQ(0, aeron_archive_context_init(&context));
    std::string captured;
    context->error_handler = [](void *clientd, int, const char *message)
    {
        *static_cast<std::string *>(clientd) = message;
    };
    context->error_handler_clientd = &captured;
    const char message[] = {'b','a','d','X','Y','Z'};
    aeron_archive_context_invoke_error_handler_n(context, 77, 1, message, 3);
    EXPECT_NE(std::string::npos, captured.find("correlationId=77"));
    EXPECT_NE(std::string::npos, captured.find("error: bad"));
    EXPECT_EQ(std::string::npos, captured.find("XYZ"));
    aeron_archive_context_invoke_error_handler_n(context, 78, 1, message, 0);
    EXPECT_EQ(std::string::npos, captured.find("bad"));
    aeron_archive_context_close(context);
}

extern "C" int aeron_archive_async_connect_test_transition_failure(int64_t allocation_stage);

TEST(NativeArchiveFailureTest, terminalTransitionConsumesOwnerAtEveryFailureStage)
{
    AllocationReset reset;
    for (int stage = 0; stage < 9; ++stage)
    {
        EXPECT_EQ(-1, aeron_archive_async_connect_test_transition_failure(stage));
    }
}

TEST(NativeArchiveFailureTest, sourceIdentityIsBoundedAndFinalCounterIsIncluded)
{
    alignas(64) std::array<uint8_t, AERON_COUNTER_METADATA_LENGTH * 2> metadata{};
    alignas(64) std::array<uint8_t, AERON_COUNTER_VALUE_LENGTH * 2> values{};
    aeron_counters_reader_t reader{};
    ASSERT_EQ(0, aeron_counters_reader_init(&reader, metadata.data(), metadata.size(), values.data(), values.size()));
    auto first = reinterpret_cast<aeron_counter_metadata_descriptor_t *>(metadata.data());
    first->state = AERON_COUNTER_RECORD_RECLAIMED;
    auto last = reinterpret_cast<aeron_counter_metadata_descriptor_t *>(metadata.data() + AERON_COUNTER_METADATA_LENGTH);
    last->state = AERON_COUNTER_RECORD_ALLOCATED;
    last->type_id = 100;
    int64_t recording_id = 42;
    std::memcpy(last->key, &recording_id, sizeof(recording_id));
    EXPECT_EQ(1, aeron_archive_recording_pos_find_counter_id_by_recording_id(&reader, recording_id));
    char output[128]{};
    for (int32_t length : {-1, INT32_MAX, 97})
    {
        std::memcpy(last->key + 12, &length, sizeof(length));
        size_t capacity = sizeof(output);
        EXPECT_EQ(-1, aeron_archive_recording_pos_get_source_identity(&reader, 1, output, &capacity));
    }
    for (int32_t length : {0, 96})
    {
        std::memcpy(last->key + 12, &length, sizeof(length));
        std::memset(last->key + 16, 'x', length);
        size_t capacity = sizeof(output);
        EXPECT_EQ(0, aeron_archive_recording_pos_get_source_identity(&reader, 1, output, &capacity));
        EXPECT_EQ(static_cast<size_t>(length), capacity);
    }
    last->state = AERON_COUNTER_RECORD_RECLAIMED;
    EXPECT_EQ(AERON_NULL_COUNTER_ID, aeron_archive_recording_pos_find_counter_id_by_recording_id(&reader, recording_id));
    last->state = AERON_COUNTER_RECORD_ALLOCATED;
    last->type_id = 99;
    EXPECT_EQ(AERON_NULL_COUNTER_ID, aeron_archive_recording_pos_find_counter_id_by_recording_id(&reader, recording_id));
    last->type_id = 100;
    first->state = AERON_COUNTER_RECORD_UNUSED;
    EXPECT_EQ(AERON_NULL_COUNTER_ID, aeron_archive_recording_pos_find_counter_id_by_recording_id(&reader, recording_id));
}

TEST(NativeArchiveFailureTest, ownsUnconcludedClientCanClose)
{
    aeron_archive_context_t *context = nullptr;
    ASSERT_EQ(0, aeron_archive_context_init(&context));
    context->owns_aeron_client = true;
    ASSERT_EQ(nullptr, context->aeron);
    EXPECT_EQ(0, aeron_archive_context_close(context));
}

TEST(NativeArchiveFailureTest, concludeFailingAfterTheOwnedClientStartedClosesItKeepsTheErrorAndCanRetry)
{
    const std::string dir = std::string(std::getenv("TMPDIR") ? std::getenv("TMPDIR") : "/tmp") +
        "/aeron-native-archive-conclude-" + std::to_string(getpid());
    aeron::EmbeddedMediaDriver driver;
    driver.aeronDir(dir);
    driver.start();
    aeron_archive_context_t *context = nullptr;
    ASSERT_EQ(0, aeron_archive_context_init(&context));
    ASSERT_EQ(0, aeron_archive_context_set_aeron_directory_name(context, dir.c_str()));
    ASSERT_EQ(0, aeron_archive_context_set_control_response_channel(context, "aeron:udp?endpoint=localhost:0"));
    ASSERT_EQ(0, aeron_archive_context_set_control_request_channel(context, "not a uri"));
    EXPECT_EQ(-1, aeron_archive_context_conclude(context));
    EXPECT_NE(0, aeron_errcode());
    EXPECT_EQ(std::string::npos, std::string(aeron_errmsg()).find("required")) << aeron_errmsg();
    EXPECT_NE(std::string(), std::string(aeron_errmsg()));
    EXPECT_EQ(nullptr, context->aeron);
    EXPECT_FALSE(context->owns_aeron_client);
    ASSERT_EQ(0, aeron_archive_context_set_control_request_channel(context, "aeron:udp?endpoint=localhost:8010"));
    EXPECT_EQ(0, aeron_archive_context_conclude(context)) << aeron_errmsg();
    EXPECT_NE(nullptr, context->aeron);
    EXPECT_TRUE(context->owns_aeron_client);
    EXPECT_EQ(0, aeron_archive_context_close(context));
    driver.stop();
}

extern "C"
{
#include "aeron_archive_client/controlResponse.h"
#include "aeron_archive_client/messageHeader.h"
aeron_controlled_fragment_handler_action_t aeron_archive_recording_descriptor_poller_on_fragment(
    void *, const uint8_t *, size_t, aeron_header_t *);
aeron_controlled_fragment_handler_action_t aeron_archive_recording_subscription_descriptor_poller_on_fragment(
    void *, const uint8_t *, size_t, aeron_header_t *);
}

TEST(NativeArchiveFailureTest, exactEncodedErrorsThroughBothDescriptorPollers)
{
    AllocationReset reset;
    for (bool subscription : {false, true})
    {
        for (int64_t correlation : {42LL, 77LL})
        {
            for (uint32_t message_length : {0U, 3U})
            {
                for (bool allocation_failure : {false, true})
                {
                    std::array<char, 512> bytes;
                    bytes.fill('Q');
                    aeron_archive_client_messageHeader header{};
                    ASSERT_NE(nullptr, aeron_archive_client_messageHeader_wrap(
                        &header, bytes.data(), 0, aeron_archive_client_messageHeader_sbe_schema_version(), bytes.size()));
                    aeron_archive_client_messageHeader_set_blockLength(&header, aeron_archive_client_controlResponse_sbe_block_length());
                    aeron_archive_client_messageHeader_set_templateId(&header, aeron_archive_client_controlResponse_sbe_template_id());
                    aeron_archive_client_messageHeader_set_schemaId(&header, aeron_archive_client_controlResponse_sbe_schema_id());
                    aeron_archive_client_messageHeader_set_version(&header, aeron_archive_client_controlResponse_sbe_schema_version());
                    aeron_archive_client_controlResponse response{};
                    ASSERT_NE(nullptr, aeron_archive_client_controlResponse_wrap_for_encode(
                        &response, bytes.data(), aeron_archive_client_messageHeader_encoded_length(), bytes.size()));
                    aeron_archive_client_controlResponse_set_controlSessionId(&response, 11);
                    aeron_archive_client_controlResponse_set_correlationId(&response, correlation);
                    aeron_archive_client_controlResponse_set_relevantId(&response, 1);
                    aeron_archive_client_controlResponse_set_code(&response, aeron_archive_client_controlResponseCode_ERROR);
                    const char message[] = {'b', 'a', 'd'};
                    ASSERT_NE(nullptr, aeron_archive_client_controlResponse_put_errorMessage(&response, message, message_length));
                    const size_t frame_length = aeron_archive_client_messageHeader_encoded_length() +
                        aeron_archive_client_controlResponse_encoded_length(&response);
                    ASSERT_EQ('Q', bytes[frame_length]);
                    std::string captured;
                    aeron_archive_context_t context{};
                    context.error_handler = [](void *clientd, int, const char *text)
                    {
                        *static_cast<std::string *>(clientd) = text;
                    };
                    context.error_handler_clientd = &captured;
                    aeron_archive_recording_descriptor_poller_t recording{};
                    recording.ctx = &context;
                    recording.control_session_id = 11;
                    recording.correlation_id = 42;
                    aeron_archive_recording_subscription_descriptor_poller_t subscriptions{};
                    subscriptions.ctx = &context;
                    subscriptions.control_session_id = 11;
                    subscriptions.correlation_id = 42;
                    aeron_alloc_fail_after(allocation_failure ? 0 : -1);
                    auto action = subscription ?
                        aeron_archive_recording_subscription_descriptor_poller_on_fragment(
                            &subscriptions, reinterpret_cast<const uint8_t *>(bytes.data()), frame_length, nullptr) :
                        aeron_archive_recording_descriptor_poller_on_fragment(
                            &recording, reinterpret_cast<const uint8_t *>(bytes.data()), frame_length, nullptr);
                    aeron_alloc_fail_after(-1);
                    if (correlation == 42)
                    {
                        EXPECT_EQ(AERON_ACTION_BREAK, action);
                        EXPECT_TRUE(subscription ? subscriptions.error_on_fragment : recording.error_on_fragment);
                        EXPECT_TRUE(captured.empty());
                        EXPECT_NE(std::string::npos, std::string(aeron_errmsg()).find("correlation_id=42"));
                        EXPECT_EQ(std::string::npos, std::string(aeron_errmsg()).find("QQQ"));
                    }
                    else
                    {
                        EXPECT_EQ(AERON_ACTION_CONTINUE, action);
                        EXPECT_FALSE(subscription ? subscriptions.error_on_fragment : recording.error_on_fragment);
                        if (allocation_failure)
                        {
                            EXPECT_EQ("unable to allocate archive error message", captured);
                        }
                        else
                        {
                            EXPECT_NE(std::string::npos, captured.find("correlationId=77"));
                            EXPECT_EQ(std::string::npos, captured.find("QQQ"));
                            EXPECT_EQ(message_length != 0, captured.find("bad") != std::string::npos);
                        }
                    }
                }
            }
        }
    }
}

extern "C"
{
#include "aeron_archive_client/challenge.h"
#include "aeron_archive_client/recordingSignalEvent.h"
aeron_controlled_fragment_handler_action_t aeron_archive_control_response_poller_on_fragment(
    void *, const uint8_t *, size_t, aeron_header_t *);
void aeron_archive_control_response_poller_reset(aeron_archive_control_response_poller_t *);
}

TEST(NativeArchiveFailureTest, contextDuplicateCleansEveryPartialCopyAndPreservesSource)
{
    AllocationReset reset;
    aeron_archive_context_t *source = nullptr;
    ASSERT_EQ(0, aeron_archive_context_init(&source));
    ASSERT_EQ(0, aeron_archive_context_set_control_request_channel(source, "aeron:ipc?alias=request"));
    ASSERT_EQ(0, aeron_archive_context_set_control_response_channel(source, "aeron:ipc?alias=response"));
    ASSERT_EQ(0, aeron_archive_context_set_recording_events_channel(source, "aeron:ipc?alias=events"));
    const char *request = source->control_request_channel;
    const char *response = source->control_response_channel;
    const char *events = source->recording_events_channel;
    void *idle_state = source->idle_strategy_state;
    for (int stage = 0; stage < 4; ++stage)
    {
        aeron_archive_context_t *copy = nullptr;
        aeron_alloc_fail_after(stage);
        EXPECT_EQ(-1, aeron_archive_context_duplicate(&copy, source)) << stage;
        EXPECT_EQ(ENOMEM, aeron_errcode()) << stage;
        EXPECT_EQ(nullptr, copy);
        EXPECT_EQ(request, source->control_request_channel);
        EXPECT_EQ(response, source->control_response_channel);
        EXPECT_EQ(events, source->recording_events_channel);
        EXPECT_EQ(idle_state, source->idle_strategy_state);
        EXPECT_STREQ("aeron:ipc?alias=request", request);
        EXPECT_STREQ("aeron:ipc?alias=response", response);
        EXPECT_STREQ("aeron:ipc?alias=events", events);
        aeron_alloc_fail_after(-1);
        ASSERT_EQ(0, aeron_archive_context_duplicate(&copy, source));
        EXPECT_NE(request, copy->control_request_channel);
        EXPECT_NE(response, copy->control_response_channel);
        EXPECT_NE(events, copy->recording_events_channel);
        EXPECT_EQ(idle_state, copy->idle_strategy_state);
        EXPECT_FALSE(copy->owns_idle_strategy);
        ASSERT_EQ(0, aeron_archive_context_close(copy));
    }
    ASSERT_EQ(0, aeron_archive_context_set_control_request_channel(source, "aeron:ipc?alias=retry"));
    EXPECT_STREQ("aeron:ipc?alias=retry", source->control_request_channel);
    ASSERT_EQ(0, aeron_archive_context_close(source));
}

static std::vector<char> encodeGrowthControl(bool challenge, const std::string &payload)
{
    std::vector<char> bytes(payload.size() + 128);
    aeron_archive_client_messageHeader header{};
    aeron_archive_client_messageHeader_wrap(&header, bytes.data(), 0,
        aeron_archive_client_messageHeader_sbe_schema_version(), bytes.size());
    aeron_archive_client_messageHeader_set_schemaId(&header, aeron_archive_client_messageHeader_sbe_schema_id());
    aeron_archive_client_messageHeader_set_version(&header, aeron_archive_client_messageHeader_sbe_schema_version());
    size_t encoded_length;
    if (challenge)
    {
        aeron_archive_client_messageHeader_set_blockLength(&header, aeron_archive_client_challenge_sbe_block_length());
        aeron_archive_client_messageHeader_set_templateId(&header, aeron_archive_client_challenge_sbe_template_id());
        aeron_archive_client_challenge codec{};
        aeron_archive_client_challenge_wrap_for_encode(
            &codec, bytes.data(), aeron_archive_client_messageHeader_encoded_length(), bytes.size());
        aeron_archive_client_challenge_set_controlSessionId(&codec, 11);
        aeron_archive_client_challenge_set_correlationId(&codec, 42);
        aeron_archive_client_challenge_set_version(&codec, 1);
        aeron_archive_client_challenge_put_encodedChallenge(&codec, payload.data(), payload.size());
        encoded_length = aeron_archive_client_challenge_encoded_length(&codec);
    }
    else
    {
        aeron_archive_client_messageHeader_set_blockLength(&header, aeron_archive_client_controlResponse_sbe_block_length());
        aeron_archive_client_messageHeader_set_templateId(&header, aeron_archive_client_controlResponse_sbe_template_id());
        aeron_archive_client_controlResponse codec{};
        aeron_archive_client_controlResponse_wrap_for_encode(
            &codec, bytes.data(), aeron_archive_client_messageHeader_encoded_length(), bytes.size());
        aeron_archive_client_controlResponse_set_controlSessionId(&codec, 11);
        aeron_archive_client_controlResponse_set_correlationId(&codec, 42);
        aeron_archive_client_controlResponse_set_relevantId(&codec, 1);
        aeron_archive_client_controlResponse_set_code(&codec, aeron_archive_client_controlResponseCode_ERROR);
        aeron_archive_client_controlResponse_put_errorMessage(&codec, payload.data(), payload.size());
        encoded_length = aeron_archive_client_controlResponse_encoded_length(&codec);
    }
    bytes.resize(aeron_archive_client_messageHeader_encoded_length() + encoded_length);
    return bytes;
}

TEST(NativeArchiveFailureTest, growthFailureRetainsBuffersAndAllowsEmptySmallLargeAndSignalReset)
{
    AllocationReset reset;
    for (bool challenge : {false, true})
    {
        aeron_archive_control_response_poller_t *poller = nullptr;
        ASSERT_EQ(0, aeron_archive_control_response_poller_create(&poller, nullptr, 10));
        const char *original = challenge ? poller->encoded_challenge_buffer : poller->error_message;
        const size_t capacity = challenge ? poller->encoded_challenge_buffer_malloced_len : poller->error_message_malloced_len;
        const std::string large(capacity + 1, 'z');
        const auto frame = encodeGrowthControl(challenge, large);
        aeron_alloc_fail_after(0);
        EXPECT_EQ(AERON_ACTION_BREAK, aeron_archive_control_response_poller_on_fragment(
            poller, reinterpret_cast<const uint8_t *>(frame.data()), frame.size(), nullptr));
        EXPECT_EQ(ENOMEM, aeron_errcode());
        EXPECT_TRUE(poller->error_on_fragment);
        EXPECT_TRUE(poller->is_poll_complete);
        EXPECT_EQ(original, challenge ? poller->encoded_challenge_buffer : poller->error_message);
        EXPECT_EQ(capacity, challenge ? poller->encoded_challenge_buffer_malloced_len : poller->error_message_malloced_len);
        aeron_alloc_fail_after(-1);
        for (const std::string payload : {std::string(), std::string("small"), large})
        {
            aeron_archive_control_response_poller_reset(poller);
            const auto retry = encodeGrowthControl(challenge, payload);
            EXPECT_EQ(AERON_ACTION_BREAK, aeron_archive_control_response_poller_on_fragment(
                poller, reinterpret_cast<const uint8_t *>(retry.data()), retry.size(), nullptr));
            EXPECT_FALSE(poller->error_on_fragment);
            EXPECT_TRUE(poller->is_poll_complete);
            if (challenge)
            {
                EXPECT_TRUE(poller->was_challenged);
                EXPECT_EQ(payload.size(), poller->encoded_challenge.length);
                EXPECT_EQ(payload, std::string(poller->encoded_challenge.data, poller->encoded_challenge.length));
            }
            else
            {
                EXPECT_TRUE(poller->is_code_error);
                EXPECT_EQ(payload, poller->error_message);
            }
        }
        aeron_archive_control_response_poller_reset(poller);
        std::array<char, 128> bytes{};
        aeron_archive_client_messageHeader header{};
        aeron_archive_client_messageHeader_wrap(&header, bytes.data(), 0,
            aeron_archive_client_messageHeader_sbe_schema_version(), bytes.size());
        aeron_archive_client_messageHeader_set_blockLength(&header, aeron_archive_client_recordingSignalEvent_sbe_block_length());
        aeron_archive_client_messageHeader_set_templateId(&header, aeron_archive_client_recordingSignalEvent_sbe_template_id());
        aeron_archive_client_messageHeader_set_schemaId(&header, aeron_archive_client_recordingSignalEvent_sbe_schema_id());
        aeron_archive_client_messageHeader_set_version(&header, aeron_archive_client_recordingSignalEvent_sbe_schema_version());
        aeron_archive_client_recordingSignalEvent signal{};
        aeron_archive_client_recordingSignalEvent_wrap_for_encode(
            &signal, bytes.data(), aeron_archive_client_messageHeader_encoded_length(), bytes.size());
        aeron_archive_client_recordingSignalEvent_set_controlSessionId(&signal, 11);
        aeron_archive_client_recordingSignalEvent_set_correlationId(&signal, 42);
        aeron_archive_client_recordingSignalEvent_set_recordingId(&signal, 7);
        aeron_archive_client_recordingSignalEvent_set_subscriptionId(&signal, 8);
        aeron_archive_client_recordingSignalEvent_set_position(&signal, 96);
        aeron_archive_client_recordingSignalEvent_set_signal(&signal, aeron_archive_client_recordingSignal_START);
        EXPECT_EQ(AERON_ACTION_BREAK, aeron_archive_control_response_poller_on_fragment(poller,
            reinterpret_cast<const uint8_t *>(bytes.data()), aeron_archive_client_messageHeader_encoded_length() +
            aeron_archive_client_recordingSignalEvent_encoded_length(&signal), nullptr));
        EXPECT_TRUE(poller->is_recording_signal);
        EXPECT_EQ(7, poller->recording_id);
        aeron_archive_control_response_poller_reset(poller);
        EXPECT_FALSE(poller->is_recording_signal);
        EXPECT_FALSE(poller->error_on_fragment);
        EXPECT_EQ('\0', poller->error_message[0]);
        EXPECT_EQ('\0', poller->encoded_challenge_buffer[0]);
        ASSERT_EQ(0, aeron_archive_control_response_poller_close(poller));
    }
}

TEST(NativeArchiveFailureTest, errorMessageLongerThanItsFrameIsRejectedBeforeAnythingIsAllocated)
{
    AllocationReset reset;
    aeron_archive_control_response_poller_t *poller = nullptr;
    ASSERT_EQ(0, aeron_archive_control_response_poller_create(&poller, nullptr, 10));
    const std::string large(poller->error_message_malloced_len + 1, 'z');
    const auto frame = encodeGrowthControl(false, large);
    aeron_alloc_fail_after(0);
    EXPECT_EQ(AERON_ACTION_BREAK, aeron_archive_control_response_poller_on_fragment(
        poller, reinterpret_cast<const uint8_t *>(frame.data()), frame.size() - 8, nullptr));
    EXPECT_EQ(EINVAL, aeron_errcode());
    EXPECT_TRUE(poller->error_on_fragment);
    EXPECT_TRUE(poller->is_poll_complete);
    EXPECT_FALSE(poller->is_control_response);
    aeron_alloc_fail_after(-1);
    ASSERT_EQ(0, aeron_archive_control_response_poller_close(poller));
}
