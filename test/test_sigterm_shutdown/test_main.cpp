// Covers installTerminationHandler() and takeTerminationRequest() in src/platform/portduino/PortduinoGlue.cpp,
// which Power::powerCommandsCheck() polls to turn SIGTERM into the normal shutdown path.
//
// Why: systemctl stop and restart send SIGTERM. With no handler the kernel ended meshtasticd on the
// spot, so nothing saved on the way out and no atexit hook ran - NodeDB changes since the last save,
// queued module writes and open databases were all cut off. The handler may only set a flag (it runs
// in signal context); the main loop takes the flag and leaves as an admin shutdown does. One systemctl
// stop can deliver SIGTERM twice within milliseconds (systemd signals the main PID and then the whole
// cgroup, and meshtasticd-start.sh keeps a shell as the main PID), seen on a Debian 12 Pi under strace.
// A repeat must therefore change nothing; a shutdown that hangs is ended by systemd's SIGKILL.
//
// Regressions guarded: SIGTERM killing the process instead of being deferred; the request seen more
// than once, re-arming the shutdown each loop; a request reported with no signal sent; a second
// SIGTERM killing outright, which skipped the clean shutdown on every systemctl stop of the first
// version of this handler.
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

static int repeatedSigtermIsOneRequest()
{
    installTerminationHandler();
    raise(SIGTERM);
    raise(SIGTERM); // the cgroup's copy, before the main loop has run
    if (!takeTerminationRequest())
        return 13;
    raise(SIGTERM); // and one arriving after the shutdown has started
    return takeTerminationRequest() ? 14 : 0;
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

void test_repeated_sigterm_is_one_request_and_never_kills(void)
{
    const int status = runInChild(repeatedSigtermIsOneRequest);
    TEST_ASSERT_TRUE_MESSAGE(WIFEXITED(status), "a repeated SIGTERM killed the process, skipping the clean shutdown");
    TEST_ASSERT_EQUAL_INT(0, WEXITSTATUS(status));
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
    RUN_TEST(test_repeated_sigterm_is_one_request_and_never_kills);
#endif
    exit(UNITY_END());
}

void loop() {}
