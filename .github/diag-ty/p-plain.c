/* Probe: signals to a thread running its own loop, no application handler. */

#include "common.h"

#define SIGNALS 50

struct state
{
  volatile LONG sent, delivered, ms, done;
};

static struct state *st;
static volatile LONG ready, handled;
static volatile int quit;

static void
on_signal (int sig)
{
  InterlockedIncrement (&handled);
}

static void *
target (void *arg)
{
  ready = 1;
  while (!quit)
    __builtin_ia32_pause ();
  return NULL;
}

static void
scenario (void)
{
  pthread_t t;
  long start, end;
  int timeouts = 0;

  signal (SIGUSR1, on_signal);
  if (pthread_create (&t, NULL, target, NULL) || !wait_for (&ready, 1, 3000))
    _exit (2);
  usleep (100000);

  start = now_ms ();
  end = start + 35000;
  for (int i = 0; i < SIGNALS && timeouts < 3 && now_ms () < end; ++i)
    {
      LONG before = handled;

      st->sent = i + 1;
      pthread_kill (t, SIGUSR1);
      if (!wait_for (&handled, before + 1, 3000))
	++timeouts;
      else
	{
	  timeouts = 0;
	  st->delivered++;
	}
      st->ms = now_ms () - start;
    }
  quit = 1;
  pthread_join (t, NULL);
  st->done = 1;
}

int
main (void)
{
  int status, hang, pass;

  print_runtime ("p-plain");
  st = shared_page ();
  hang = run_child (scenario, &status, 40000);
  pass = !hang && status == 0 && st->done && st->delivered == SIGNALS;
  printf ("RESULT p-plain loop %s %sstatus=0x%x sent=%ld delivered=%ld/%d "
	  "total_ms=%ld winexit=0x%lx\n", pass ? "PASS" : "FAIL", hang ? "HANG " : "",
	  status, (long) st->sent, (long) st->delivered, SIGNALS, (long) st->ms,
	  (unsigned long) last_winexit);
  return pass ? 0 : 1;
}
