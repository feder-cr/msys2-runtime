/* A signal handler which interrupted user code forks and returns, in the
   parent and in the child. */

#include "common.h"

#define ROUNDS 5

struct state
{
  volatile LONG delivered, waited, grandchild_hang;
  volatile int grandchild_status, fork_errno;
  volatile DWORD grandchild_winexit;
};

static struct state *st;
static pthread_t main_thread;
static volatile pid_t fork_ret = -2;
static volatile sig_atomic_t delivered, give_up;

static void
on_signal (int sig)
{
  fork_ret = fork ();
  if (fork_ret < 0)
    st->fork_errno = errno;
  delivered = 1;
}

static void *
sender (void *arg)
{
  usleep (100000);
  pthread_kill (main_thread, SIGUSR1);
  usleep (4000000);
  give_up = 1;
  return NULL;
}

static void
scenario (void)
{
  pthread_t t;
  int status;

  main_thread = pthread_self ();
  signal (SIGUSR1, on_signal);
  if (pthread_create (&t, NULL, sender, NULL))
    _exit (2);
  while (!delivered && !give_up)
    __builtin_ia32_pause ();
  if (fork_ret == 0)
    _exit (0);
  st->delivered = delivered;
  if (fork_ret < 0)
    _exit (3);
  st->grandchild_hang = wait_child (fork_ret, &status, 3000) != 0;
  st->grandchild_status = status;
  st->grandchild_winexit = last_winexit;
  st->waited = 1;
  _exit (0);
}

int
main (void)
{
  int passed = 0;

  print_runtime ("signal-fork-handler");
  st = shared_page ();
  for (int i = 1; i <= ROUNDS; ++i)
    {
      int status, hang, ok;

      memset (st, 0, sizeof *st);
      hang = run_child (scenario, &status, 9000);
      ok = !hang && status == 0 && st->delivered && st->waited
	   && !st->grandchild_hang && st->grandchild_status == 0;
      passed += ok;
      printf ("INFO signal-fork-handler round %d %s %sparent_status=0x%x "
	      "delivered=%ld waited=%ld fork_errno=%d %sfork_child_status=0x%x "
	      "fork_child_winexit=0x%lx\n",
	      i, ok ? "ok" : "bad", hang ? "HANG " : "", status,
	      (long) st->delivered, (long) st->waited, st->fork_errno,
	      st->grandchild_hang ? "HANG " : "", st->grandchild_status,
	      (unsigned long) st->grandchild_winexit);
    }
  printf ("RESULT signal-fork-handler fork %s passed=%d/%d\n",
	  passed == ROUNDS ? "PASS" : "FAIL", passed, ROUNDS);
  return passed == ROUNDS ? 0 : 1;
}
