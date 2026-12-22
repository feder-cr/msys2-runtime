/* Probe: which Rip and Rsp an SA_SIGINFO handler sees for a thread which was
   interrupted in its own loop, compared with where that thread resumes. */

#include <ucontext.h>
#include "common.h"

#define SIGNALS 20

struct sample
{
  uint64_t rip, rsp, resume_rip, resume_rsp;
  int stepped;
};

struct state
{
  volatile LONG sent, delivered, stepped, inside, equal, done;
  struct sample example;
  int have_bad;
  char module[MAX_PATH];
};

extern char loop_begin[], loop_end[];

static struct state *st;
static volatile LONG ready, handled, steps;
static volatile int quit;
static volatile DWORD target_tid;
static volatile uint64_t seen_rip, seen_rsp, step_rip, step_rsp;

static LONG CALLBACK
app_handler (EXCEPTION_POINTERS *ep)
{
  if (GetCurrentThreadId () == target_tid
      && ep->ExceptionRecord->ExceptionCode == (DWORD) STATUS_SINGLE_STEP)
    {
      step_rip = ep->ContextRecord->Rip;
      step_rsp = ep->ContextRecord->Rsp;
      InterlockedIncrement (&steps);
    }
  return EXCEPTION_CONTINUE_SEARCH;
}

static void
on_signal (int sig, siginfo_t *si, void *arg)
{
  ucontext_t *uc = arg;

  seen_rip = uc->uc_mcontext.rip;
  seen_rsp = uc->uc_mcontext.rsp;
  InterlockedIncrement (&handled);
}

static __attribute__ ((noinline, noclone)) void
spin (void)
{
  __asm__ volatile (".globl loop_begin\n"
		    "loop_begin:\n"
		    "\tpause\n"
		    "\tcmpl $0, %0\n"
		    "\tje loop_begin\n"
		    ".globl loop_end\n"
		    "loop_end:\n"
		    : : "m" (quit) : "cc", "memory");
}

static void *
target (void *arg)
{
  target_tid = GetCurrentThreadId ();
  ready = 1;
  spin ();
  return NULL;
}

static void
scenario (void)
{
  struct sigaction sa = { 0 };
  pthread_t t;
  long end = now_ms () + 35000;
  int timeouts = 0;

  sa.sa_sigaction = on_signal;
  sa.sa_flags = SA_SIGINFO;
  sigaction (SIGUSR1, &sa, NULL);
  AddVectoredExceptionHandler (1, app_handler);
  if (pthread_create (&t, NULL, target, NULL) || !wait_for (&ready, 1, 3000))
    _exit (2);
  usleep (100000);

  for (int i = 0; i < SIGNALS && timeouts < 3 && now_ms () < end; ++i)
    {
      LONG before = handled, steps_before = steps;
      struct sample s;
      int bad;

      st->sent = i + 1;
      pthread_kill (t, SIGUSR1);
      if (!wait_for (&handled, before + 1, 3000))
	{
	  ++timeouts;
	  continue;
	}
      timeouts = 0;
      usleep (5000);
      s.rip = seen_rip;
      s.rsp = seen_rsp;
      s.stepped = steps != steps_before;
      s.resume_rip = s.stepped ? step_rip : 0;
      s.resume_rsp = s.stepped ? step_rsp : 0;
      int inside = s.rip >= (uintptr_t) loop_begin
		   && s.rip < (uintptr_t) loop_end;
      st->delivered++;
      st->inside += inside;
      st->stepped += s.stepped;
      st->equal += s.stepped && s.rip == s.resume_rip;
      bad = !inside || (s.stepped && s.rip != s.resume_rip);
      if (!st->have_bad)
	{
	  HMODULE mod;

	  st->example = s;
	  st->have_bad = bad;
	  strcpy (st->module, "none");
	  if (GetModuleHandleExA (GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS
				  | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
				  (LPCSTR) (uintptr_t) s.rip, &mod))
	    GetModuleFileNameA (mod, st->module, sizeof st->module);
	}
    }
  quit = 1;
  pthread_join (t, NULL);
  st->done = 1;
}

int
main (void)
{
  int status, hang, pass;

  print_runtime ("p-siginfo");
  st = shared_page ();
  hang = run_child (scenario, &status, 40000);
  pass = !hang && status == 0 && st->done && st->delivered == SIGNALS
	 && st->inside == st->delivered && st->equal == st->stepped;
  printf ("INFO p-siginfo example handler_rip=0x%llx module=%s "
	  "loop=[0x%llx,0x%llx) stepped=%d resume_rip=0x%llx "
	  "handler_rsp=0x%llx resume_rsp=0x%llx\n",
	  (unsigned long long) st->example.rip, st->module,
	  (unsigned long long) (uintptr_t) loop_begin,
	  (unsigned long long) (uintptr_t) loop_end, st->example.stepped,
	  (unsigned long long) st->example.resume_rip,
	  (unsigned long long) st->example.rsp,
	  (unsigned long long) st->example.resume_rsp);
  printf ("RESULT p-siginfo rip %s %sstatus=0x%x sent=%ld delivered=%ld/%d "
	  "rip_in_loop=%ld stepped=%ld rip_equals_resume=%ld winexit=0x%lx\n",
	  pass ? "PASS" : "FAIL", hang ? "HANG " : "", status, (long) st->sent,
	  (long) st->delivered, SIGNALS, (long) st->inside, (long) st->stepped,
	  (long) st->equal, (unsigned long) last_winexit);
  return pass ? 0 : 1;
}
