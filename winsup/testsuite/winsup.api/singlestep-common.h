/* Helpers for singlestep-timeout.c and singlestep-inflight.c.

   Both tests exercise the single-step wait in _cygtls::interrupt_now().
   The DLL has a one-shot test hook for each of them (see
   singlestep_test_hook () in exceptions.cc).  The test asks for a hook by
   setting CYGWIN_TEST_SINGLESTEP in the environment of a child process it
   re-executes itself as, since the DLL reads that variable once at startup.
   The hook reports back through the Win32 environment variables
   CYGWIN_TEST_SINGLESTEP_HOOK and CYGWIN_TEST_SINGLESTEP_TIMEOUT.

   A failure of what these tests check can kill the process with
   STATUS_SINGLE_STEP, and cygrun turns that exit code into one that looks
   like success.  So the scenario runs in a child, and the parent decides
   from what the child reports through a pipe plus its wait status.

   This file is part of Cygwin.

   This software is a copyrighted work licensed under the terms of the
   Cygwin license.  Please consult the file "CYGWIN_LICENSE" for details. */

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include <windows.h>

#define SS_DEADLINE_MS 10000
#define SS_PARENT_DEADLINE_MS 40000

static volatile int ss_ready;
static volatile int ss_signaled;
static volatile DWORD ss_tid;
static volatile unsigned long long ss_spin;

static void
ss_handler (int sig)
{
  ss_signaled = 1;
}

/* The target of the signal: spins in user code, so that interrupt_now() has
   an instruction to single-step.  */
static void *
ss_spinner (void *arg)
{
  ss_tid = GetCurrentThreadId ();
  ss_ready = 1;
  while (!ss_signaled)
    ss_spin++;
  return NULL;
}

static int
ss_wait_flag (volatile int *flag)
{
  ULONGLONG start = GetTickCount64 ();

  while (!*flag)
    {
      if (GetTickCount64 () - start > SS_DEADLINE_MS)
	return 0;
      Sleep (1);
    }
  return 1;
}

static int
ss_wait_env (const char *name, char *val, DWORD size)
{
  ULONGLONG start = GetTickCount64 ();
  DWORD n;

  while ((n = GetEnvironmentVariableA (name, val, size)) == 0 || n >= size)
    {
      if (GetTickCount64 () - start > SS_DEADLINE_MS)
	return 0;
      Sleep (1);
    }
  return 1;
}

/* Start the spinner thread, with the SIGUSR1 handler installed.  */
static int
ss_start_target (pthread_t *t)
{
  struct sigaction sa;

  memset (&sa, 0, sizeof sa);
  sa.sa_handler = ss_handler;
  if (sigaction (SIGUSR1, &sa, NULL) < 0
      || pthread_create (t, NULL, ss_spinner, NULL) != 0
      || !ss_wait_flag (&ss_ready))
    return 0;
  Sleep (100); /* let it settle into the loop */
  return 1;
}

/* Tell the parent how the scenario ended and exit.  */
static void
ss_report (int fd, int ok, const char *fmt, ...)
{
  char msg[256], line[320];
  va_list ap;

  va_start (ap, fmt);
  vsnprintf (msg, sizeof msg, fmt, ap);
  va_end (ap);
  snprintf (line, sizeof line, "RESULT %s %s", ok ? "PASS" : "FAIL", msg);
  fputs (line, stderr);
  write (fd, line, strlen (line));
  exit (ok ? 0 : 1);
}

/* Wait for the attempt to end in the timeout the hook forces, and check that
   the hook ran.  */
static void
ss_wait_for_timeout (int fd)
{
  char val[32], testing[32] = "", trigger[32] = "", seen[96] = "";
  int timeout = ss_wait_env ("CYGWIN_TEST_SINGLESTEP_TIMEOUT", val,
			     sizeof val);
  int hook = GetEnvironmentVariableA ("CYGWIN_TEST_SINGLESTEP_HOOK", NULL, 0);

  if (timeout && hook)
    {
      fprintf (stderr, "the hook and the timeout ran\n");
      return;
    }
  GetEnvironmentVariableA ("CYGWIN_TESTING", testing, sizeof testing);
  GetEnvironmentVariableA ("CYGWIN_TEST_SINGLESTEP", trigger, sizeof trigger);
  GetEnvironmentVariableA ("CYGWIN_TEST_SINGLESTEP_SEEN", seen, sizeof seen);
  ss_report (fd, 0, "the hook or the timeout did not run (hook %d, timeout %d,"
	     " signal delivered %d, CYGWIN_TESTING \"%s\","
	     " CYGWIN_TEST_SINGLESTEP \"%s\", seen \"%s\")\n",
	     hook != 0, timeout, ss_signaled, testing, trigger, seen);
}

typedef void (*ss_scenario_t) (int fd);

/* Parent: run the scenario in a child that has the hook enabled and decide
   from what the child reported.  Child: run the scenario.  */
static int
ss_main (int argc, char **argv, const char *name, const char *hook,
	 ss_scenario_t scenario)
{
#ifndef __x86_64__
  printf ("SKIP: %s: x86_64 only\n", name);
  return 0;
#else
  char exe[MAX_PATH], fdarg[16], buf[512];
  int fds[2], status = 0, len = 0, timed_out = 0, ok;
  ULONGLONG start;
  pid_t pid;

  if (argc > 2 && strcmp (argv[1], "child") == 0)
    {
      scenario (atoi (argv[2]));
      return 2; /* not reached: the scenario always reports */
    }

  if (!GetModuleFileNameA (NULL, exe, sizeof exe) || pipe (fds) < 0)
    {
      printf ("FAIL: %s: cannot set up the child\n", name);
      return 1;
    }
  setenv ("CYGWIN_TEST_SINGLESTEP", hook, 1);
  pid = fork ();
  if (pid < 0)
    {
      printf ("FAIL: %s: fork: %s\n", name, strerror (errno));
      return 1;
    }
  if (pid == 0)
    {
      close (fds[0]);
      snprintf (fdarg, sizeof fdarg, "%d", fds[1]);
      execl (exe, exe, "child", fdarg, (char *) NULL);
      _exit (127);
    }
  unsetenv ("CYGWIN_TEST_SINGLESTEP");
  close (fds[1]);

  start = GetTickCount64 ();
  for (;;)
    {
      struct pollfd pfd = { fds[0], POLLIN, 0 };
      ULONGLONG used = GetTickCount64 () - start;
      int n;

      if (used >= SS_PARENT_DEADLINE_MS)
	n = 0;
      else
	n = poll (&pfd, 1, SS_PARENT_DEADLINE_MS - used);
      if (n < 0 && errno == EINTR)
	continue;
      if (n <= 0)
	{
	  timed_out = 1;
	  kill (pid, SIGKILL);
	  break;
	}
      n = read (fds[0], buf + len, sizeof buf - 1 - len);
      if (n <= 0)
	break; /* EOF: the child is gone */
      len += n;
    }
  buf[len] = '\0';
  while (waitpid (pid, &status, 0) < 0 && errno == EINTR)
    ;

  ok = !timed_out && WIFEXITED (status) && WEXITSTATUS (status) == 0
       && strstr (buf, "RESULT PASS") != NULL;
  if (ok)
    printf ("PASS: %s: %s", name, strstr (buf, "RESULT PASS") + 12);
  else if (timed_out)
    printf ("FAIL: %s: the child did not finish\n", name);
  else if (WIFSIGNALED (status))
    printf ("FAIL: %s: the child died of signal %d, reported \"%s\"\n",
	    name, WTERMSIG (status), buf);
  else if (strstr (buf, "RESULT FAIL"))
    printf ("FAIL: %s: %s", name, strstr (buf, "RESULT FAIL") + 12);
  else
    printf ("FAIL: %s: the child exited with status 0x%x without a result"
	    " (reported \"%s\")\n", name, WEXITSTATUS (status), buf);
  fflush (stdout);
  return !ok;
#endif
}
