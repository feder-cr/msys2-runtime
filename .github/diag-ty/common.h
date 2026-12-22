/* Shared harness of the signal delivery probes.

   Every scenario runs in a forked child, so that the parent reads how it
   really ended.  Counters live in a shared mapping and survive the child. */

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sys/cygwin.h>

/* Windows exit code of the child wait_child() waited for last. */
static DWORD last_winexit;

static inline long
now_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000L + ts.tv_nsec / 1000000;
}

/* Wait until *V is at least WANT.  Returns nonzero on success. */
static inline int
wait_for (volatile LONG *v, LONG want, long limit_ms)
{
  long end = now_ms () + limit_ms;

  while (*v < want)
    {
      if (now_ms () > end)
	return 0;
      usleep (1000);
    }
  return 1;
}

/* Wait for PID.  Returns 0 and its raw status, or -1 after killing it when it
   does not finish within LIMIT_MS. */
static inline int
wait_child (pid_t pid, int *status, long limit_ms)
{
  long end = now_ms () + limit_ms;
  DWORD winpid = (DWORD) cygwin_internal (CW_CYGWIN_PID_TO_WINPID, pid);
  HANDLE h = OpenProcess (PROCESS_QUERY_LIMITED_INFORMATION, FALSE, winpid);
  int ret = -1;

  *status = -1;
  last_winexit = (DWORD) -1;
  while (now_ms () < end)
    {
      pid_t r = waitpid (pid, status, WNOHANG);

      if (r == pid || (r < 0 && errno != EINTR))
	{
	  ret = 0;
	  goto out;
	}
      usleep (5000);
    }
  kill (pid, SIGKILL);
  end = now_ms () + 1000;
  while (now_ms () < end && waitpid (pid, status, WNOHANG) != pid)
    usleep (5000);
out:
  if (h)
    {
      WaitForSingleObject (h, 1000);
      GetExitCodeProcess (h, &last_winexit);
      CloseHandle (h);
    }
  return ret;
}

static inline int
run_child (void (*fn) (void), int *status, long limit_ms)
{
  pid_t pid;

  fflush (NULL);
  pid = fork ();
  if (pid < 0)
    {
      printf ("INFO fork failed: %s\n", strerror (errno));
      exit (1);
    }
  if (pid == 0)
    {
      fn ();
      _exit (0);
    }
  return wait_child (pid, status, limit_ms);
}

static inline void *
shared_page (void)
{
  void *p = mmap (NULL, 4096, PROT_READ | PROT_WRITE,
		  MAP_SHARED | MAP_ANONYMOUS, -1, 0);

  if (p == MAP_FAILED)
    {
      printf ("INFO mmap failed: %s\n", strerror (errno));
      exit (1);
    }
  return p;
}

/* Print which DLL this process really loaded. */
static inline void
print_runtime (const char *test)
{
  struct utsname u;
  char path[MAX_PATH] = "?";

  setvbuf (stdout, NULL, _IONBF, 0);
  uname (&u);
  GetModuleFileNameA (GetModuleHandleA ("msys-2.0.dll"), path, sizeof path);
  printf ("INFO %s release %s dll %s\n", test, u.release, path);
}
