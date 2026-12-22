/* An application vectored handler, registered ahead of Cygwin's, raises and
   resolves an exception of its own while the single step of a signal delivery
   is being dispatched.  The delivery must survive it. */

#include "common.h"

#define APP_EXCEPTION		0xE0000451
#define PRINT_EXCEPTION_C	0x40010006
#define PRINT_EXCEPTION_WIDE_C	0x4001000A

struct state
{
  volatile LONG steps, nested, delivered, left_loop, joined;
};

static struct state *st;
static int continued;
static volatile LONG stop_flag, ready;
static volatile DWORD target_tid;

static LONG CALLBACK
app_handler (EXCEPTION_POINTERS *ep)
{
  DWORD code = ep->ExceptionRecord->ExceptionCode;

  if (GetCurrentThreadId () != target_tid)
    return EXCEPTION_CONTINUE_SEARCH;
  if (code == (DWORD) STATUS_SINGLE_STEP)
    {
      if (InterlockedIncrement (&st->steps) == 1)
	{
	  if (continued)
	    RaiseException (APP_EXCEPTION, 0, 0, NULL);
	  else
	    OutputDebugStringA ("nested");
	}
    }
  else if (continued && code == APP_EXCEPTION)
    {
      InterlockedIncrement (&st->nested);
      return EXCEPTION_CONTINUE_EXECUTION;
    }
  else if (!continued
	   && (code == PRINT_EXCEPTION_C || code == PRINT_EXCEPTION_WIDE_C))
    InterlockedIncrement (&st->nested);
  return EXCEPTION_CONTINUE_SEARCH;
}

static void
on_signal (int sig)
{
  InterlockedIncrement (&st->delivered);
  stop_flag = 1;
}

static void *
target (void *arg)
{
  target_tid = GetCurrentThreadId ();
  ready = 1;
  while (!stop_flag)
    __builtin_ia32_pause ();
  st->left_loop = 1;
  return NULL;
}

static void
scenario (void)
{
  pthread_t t;

  signal (SIGUSR1, on_signal);
  AddVectoredExceptionHandler (1, app_handler);
  if (pthread_create (&t, NULL, target, NULL))
    _exit (12);
  if (!wait_for (&ready, 1, 3000))
    _exit (13);
  usleep (100000);
  pthread_kill (t, SIGUSR1);
  if (!wait_for (&st->delivered, 1, 3000))
    stop_flag = 1;		/* lost: let the target finish */
  if (pthread_join (t, NULL))
    _exit (14);
  st->joined = 1;
}

int
main (void)
{
  static const char *name[2] = { "seh", "continued" };
  int failed = 0, skipped = 0;

  print_runtime ("singlestep-nested-handler");
  st = shared_page ();
  for (continued = 0; continued < 2; ++continued)
    {
      int status, hang;
      const char *verdict;

      memset (st, 0, sizeof *st);
      hang = run_child (scenario, &status, 10000);
      if (!st->steps && !st->nested)
	{
	  verdict = "SKIP";
	  ++skipped;
	}
      else if (!hang && status == 0 && st->delivered && st->left_loop
	       && st->joined)
	verdict = "PASS";
      else
	{
	  verdict = "FAIL";
	  ++failed;
	}
      printf ("RESULT singlestep-nested-handler %s %s %sstatus=0x%x steps=%ld "
	      "nested=%ld delivered=%ld left_loop=%ld joined=%ld winexit=0x%lx\n",
	      name[continued], verdict, hang ? "HANG " : "", status,
	      (long) st->steps, (long) st->nested, (long) st->delivered,
	      (long) st->left_loop, (long) st->joined, (unsigned long) last_winexit);
    }
  return failed ? 1 : skipped == 2 ? 77 : 0;
}
