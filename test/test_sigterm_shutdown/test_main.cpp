// Covers installTerminationHandler() and takeTerminationRequest() in src/platform/portduino/PortduinoGlue.cpp,
// which Power::powerCommandsCheck() polls to turn SIGTERM into the normal shutdown path.
//
// Why: systemctl stop and restart send SIGTERM. With no handler the kernel ended meshtasticd on the
// spot, so nothing saved on the way out and no atexit hook ran - NodeDB changes since the last save,
// queued module writes and open databases were all cut off. The handler may only set a flag (it runs
// in signal context); the main loop takes the flag and leaves as an admin shutdown does. A second
// SIGTERM must still kill outright, so a shutdown that hangs can be ended without SIGKILL.
//
// Regressions guarded: SIGTERM killing the process instead of being deferred; the request seen more
// than once, re-arming the shutdown each loop; a request reported with no signal sent; a second
// SIGTERM swallowed, leaving a stuck daemon that only SIGKILL can end.
//
// Each case runs in a forked child, because the disposition and the taken flag are process-wide and
// one-way.
#include "TestUtil.h"
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#include <unity.h>

#if !defined(_WIN32) && !defined(ARCH_PORTDUINO_WASM)

#include "platform/portduino/PortduinoGlue.h"

// Runs body in a child process and returns its raw wait status.
static int runInChild(int (*body)())
{
    fflush(stdout);
    fflush(stderr);
    const pid_t pid = fork();
    TEST_ASSERT_NOT_EQUAL(-1, pid);
    if (pid == 0)
        _exit(body());
    int status = 0;
    TEST_ASSERT_EQUAL(pid, waitpid(pid, &status, 0));
    return status;
}

static int sigtermIsDeferredAndTakenOnce()
{
    installTerminationHandler();
    raise(SIGTERM);
    if (!takeTerminationRequest())
        return 10;
    if (takeTerminationRequest())
        return 11;
    return 0;
}

static int noRequestWithoutASignal()
{
    installTerminationHandler();
    return takeTerminationRequest() ? 12 : 0;
}

static int secondSigtermKills()
{
    installTerminationHandler();
    raise(SIGTERM);
    raise(SIGTERM);
    return 13; // only reached if the second signal was swallowed
}

void setUp(void) {}
void tearDown(void) {}

void test_sigterm_is_deferred_and_taken_once(void)
{
    const int status = runInChild(sigtermIsDeferredAndTakenOnce);
    TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(status), "SIGTERM killed the process instead of setting the flag");
    TEST_ASSERT_EQUAL_INT(0, WEXITSTATUS(status));
}

void test_no_request_without_a_signal(void)
{
    const int status = runInChild(noRequestWithoutASignal);
    TEST_ASSERT_TRUE(WIFEXITED(status));
    TEST_ASSERT_EQUAL_INT(0, WEXITSTATUS(status));
}

void test_second_sigterm_kills_outright(void)
{
    const int status = runInChild(secondSigtermKills);
    TEST_ASSERT_TRUE_MESSAGE(WIFSIGNALED(status), "second SIGTERM was swallowed");
    TEST_ASSERT_EQUAL_INT(SIGTERM, WTERMSIG(status));
}

#else

void setUp(void) {}
void tearDown(void) {}

#endif

void setup()
{
    initializeTestEnvironment();
    UNITY_BEGIN();
#if !defined(_WIN32) && !defined(ARCH_PORTDUINO_WASM)
    RUN_TEST(test_sigterm_is_deferred_and_taken_once);
    RUN_TEST(test_no_request_without_a_signal);
    RUN_TEST(test_second_sigterm_kills_outright);
#endif
    exit(UNITY_END());
}

void loop() {}
