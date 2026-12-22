/* Probe: how long a signal takes to reach a thread that runs its own loop.
   Nothing sleeps here, so that the timer tick does not hide the numbers. */

#include "common.h"

#define SIGNALS 3000

struct state
{
  volatile LONG sent, delivered, done;
};

static struct state *st;
static volatile LONG ready, handled;
static volatile int quit;
static volatile LONGLONG t_handler;
static double freq;

static inline LONGLONG
qpc (void)
{
  LARGE_INTEGER v;

  QueryPerformanceCounter (&v);
  return v.QuadPart;
}

static void
on_signal (int sig)
{
  t_handler = qpc ();
  InterlockedIncrement (&handled);
  st->delivered++;
}

static void *
target (void *arg)
{
  ready = 1;
  while (!quit)
    __builtin_ia32_pause ();
  return NULL;
}

static int
cmp (const void *a, const void *b)
{
  double x = *(const double *) a, y = *(const double *) b;

  return x < y ? -1 : x > y;
}

static void
measure (pthread_t t, const char *name, double gap_us)
{
  static double lat[SIGNALS], ret[SIGNALS];
  int n = 0, lost = 0, slow = 0, late = 0;

  for (int i = 0; i < SIGNALS && lost < 3; ++i)
    {
      LONG before = handled;
      LONGLONG t0 = qpc (), t1, limit;

      st->sent++;
      pthread_kill (t, SIGUSR1);
      t1 = qpc ();
      limit = t1 + (LONGLONG) (3 * freq);
      while (handled == before && qpc () < limit)
	__builtin_ia32_pause ();
      if (handled == before)
	{
	  ++lost;
	  continue;
	}
      ret[n] = (t1 - t0) * 1e6 / freq;
      lat[n] = (t_handler - t0) * 1e6 / freq;
      if (lat[n] > 1000)
	++slow;
      if (t_handler > t1)
	++late;
      ++n;
      if (gap_us > 0)
	{
	  limit = qpc () + (LONGLONG) (gap_us * freq / 1e6);
	  while (qpc () < limit)
	    __builtin_ia32_pause ();
	}
    }
  if (!n)
    {
      printf ("LAT mode=%s n=0 lost=%d\n", name, lost);
      return;
    }
  qsort (lat, n, sizeof *lat, cmp);
  qsort (ret, n, sizeof *ret, cmp);
  printf ("LAT mode=%s n=%d lost=%d p50_us=%.1f p90_us=%.1f p99_us=%.1f "
	  "max_us=%.0f over_1ms=%d late=%d kill_p50_us=%.1f\n", name, n, lost,
	  lat[n / 2], lat[n * 9 / 10], lat[n * 99 / 100], lat[n - 1], slow,
	  late, ret[n / 2]);
}

static void
scenario (void)
{
  LARGE_INTEGER f;
  pthread_t t;

  QueryPerformanceFrequency (&f);
  freq = f.QuadPart;
  signal (SIGUSR1, on_signal);
  if (pthread_create (&t, NULL, target, NULL) || !wait_for (&ready, 1, 3000))
    _exit (2);
  usleep (100000);
  measure (t, "at-once", 0);
  measure (t, "gap", 200);
  quit = 1;
  pthread_join (t, NULL);
  st->done = 1;
}

int
main (void)
{
  int status, hang;

  print_runtime ("p-latency");
  st = shared_page ();
  hang = run_child (scenario, &status, 50000);
  printf ("END %s sent=%ld delivered=%ld status=0x%x winexit=0x%lx\n",
	  hang ? "HANG" : st->done ? "complete" : "DIED", (long) st->sent,
	  (long) st->delivered, status, (unsigned long) last_winexit);
  return 0;
}
