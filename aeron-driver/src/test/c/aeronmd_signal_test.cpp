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

#include <gtest/gtest.h>
#include <random>

#include "aeronc.h"

extern "C"
{
#include "util/aeron_fileutil.h"
int argc;
char **argv;
}

#include <sys/syscall.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/wait.h>

class AeronmdSignalTest : public testing::Test
{
};

TEST_F(AeronmdSignalTest, shouldSupportSigTerm)
{
#if !defined(__linux__)
    GTEST_SKIP();
#endif

    if (argc < 2)
    {
        FAIL() << "aeronmd path is not set";
    }

    char directory[] = "/tmp/aeron-signal-test-XXXXXX";
    ASSERT_NE(nullptr, mkdtemp(directory));
    int output[2];
    ASSERT_EQ(0, pipe(output));
    pid_t pid = fork();
    ASSERT_GE(pid, 0);
    if (pid == 0)
    {
        close(output[0]);
        dup2(output[1], STDOUT_FILENO);
        dup2(output[1], STDERR_FILENO);
        close(output[1]);
        setenv("AERON_DIR", directory, 1);
        execl(argv[1], argv[1], static_cast<char *>(nullptr));
        _exit(127);
    }
    close(output[1]);
    struct Child
    {
        pid_t pid;
        int fd;
        const char *directory;
        ~Child()
        {
            if (pid > 0) { kill(pid, SIGKILL); waitpid(pid, nullptr, 0); }
            if (fd >= 0) { close(fd); }
            aeron_delete_directory(directory);
        }
    } child{pid, output[0], directory};
    aeron_context_t *context = nullptr;
    ASSERT_EQ(0, aeron_context_init(&context));
    ASSERT_EQ(0, aeron_context_set_dir(context, directory));
    aeron_t *aeron = nullptr;
    int result = aeron_init(&aeron, context);
    if (result >= 0) { aeron_close(aeron); }
    aeron_context_close(context);
    ASSERT_GE(result, 0) << aeron_errmsg();
    char sentinel_directory[] = "/tmp/aeron-signal-sentinel-XXXXXX";
    ASSERT_NE(nullptr, mkdtemp(sentinel_directory));
    Child sentinel{-1, -1, sentinel_directory};
    sentinel.pid = fork();
    ASSERT_GE(sentinel.pid, 0);
    if (sentinel.pid == 0)
    {
        close(output[0]);
        const int sink = open("/dev/null", O_WRONLY);
        if (sink < 0) { _exit(126); }
        dup2(sink, STDOUT_FILENO);
        dup2(sink, STDERR_FILENO);
        close(sink);
        setenv("AERON_DIR", sentinel_directory, 1);
        execl(argv[1], argv[1], static_cast<char *>(nullptr));
        _exit(127);
    }
    const auto connect_to = [](const char *dir)
    {
        aeron_context_t *ctx = nullptr;
        aeron_t *client = nullptr;
        int rc = aeron_context_init(&ctx);
        if (rc >= 0) { rc = aeron_context_set_dir(ctx, dir); }
        if (rc >= 0) { rc = aeron_init(&client, ctx); }
        if (client != nullptr) { aeron_close(client); }
        if (ctx != nullptr) { aeron_context_close(ctx); }
        return rc;
    };
    ASSERT_GE(connect_to(sentinel_directory), 0) << aeron_errmsg();
    ASSERT_EQ(0, kill(pid, SIGTERM));
    int status;
    ASSERT_EQ(pid, waitpid(pid, &status, 0));
    child.pid = -1;
    ASSERT_TRUE(WIFEXITED(status));
    ASSERT_EQ(SIGTERM, WEXITSTATUS(status));
    FILE *stream = fdopen(output[0], "r");
    ASSERT_NE(nullptr, stream);
    char buf[1024];
    std::stringstream text;
    while (nullptr != fgets(buf, sizeof(buf), stream)) { text << buf; }
    fclose(stream);
    child.fd = -1;
    ASSERT_NE(std::string::npos, text.str().find("Shutting down driver"));
    int sentinel_status = 0;
    const pid_t sentinel_wait = waitpid(sentinel.pid, &sentinel_status, WNOHANG);
    if (sentinel_wait == sentinel.pid) { sentinel.pid = -1; }
    ASSERT_EQ(0, sentinel_wait);
    ASSERT_EQ(0, kill(sentinel.pid, 0));
    ASSERT_GE(connect_to(sentinel_directory), 0) << aeron_errmsg();
    ASSERT_EQ(0, kill(sentinel.pid, SIGTERM));
    ASSERT_EQ(sentinel.pid, waitpid(sentinel.pid, &sentinel_status, 0));
    sentinel.pid = -1;
    ASSERT_TRUE(WIFEXITED(sentinel_status));
    ASSERT_EQ(SIGTERM, WEXITSTATUS(sentinel_status));

}

GTEST_API_ int main(int t_argc, char **t_argv){

    argc = t_argc;
    argv = t_argv;

    printf("Initializing gtest \n");
    ::testing::InitGoogleTest(&argc, argv);

    return RUN_ALL_TESTS();
}