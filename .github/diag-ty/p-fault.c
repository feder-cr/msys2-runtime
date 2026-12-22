/* Probe: the interrupted loop faults on every iteration and an application
   vectored handler resolves the fault by skipping the instruction. */

#include "common.h"

#define SIGNALS 200
#define FAULT_INSN_LEN 2	/* movb (%rcx), %al */

struct state
{
  volatile LONG sent, delivered, faults, faults_tf, done;
};

extern char fault_insn[];

static struct state *st;
static volatile LONG ready, handled;
static volatile int quit;
static volatile DWORD target_tid;
static char *page;

static LONG CALLBACK
app_handler (EXCEPTION_POINTERS *ep)
{
  EXCEPTION_RECORD *er = ep->ExceptionRecord;

  if (GetCurrentThreadId () != target_tid
      || er->ExceptionCode != (DWORD) STATUS_ACCESS_VIOLATION
      || ep->ContextRecord->Rip != (uintptr_t) fault_insn
      || er->ExceptionInformation[1] != (uintptr_t) page)
    return EXCEPTION_CONTINUE_SEARCH;
  InterlockedIncrement (&st->faults);
  if (ep->ContextRecord->EFlags & 0x100)
    InterlockedIncrement (&st->faults_tf);
  ep->ContextRecord->Rip += FAULT_INSN_LEN;
  return EXCEPTION_CONTINUE_EXECUTION;
}

static void
on_signal (int sig)
{
  InterlockedIncrement (&handled);
}

static __attribute__ ((noinline, noclone)) void
fault_loop (void)
{
  __asm__ volatile (".globl fault_insn\n"
		    "fault_insn:\n"
		    "\tmovb (%%rcx), %%al\n"
		    "\tcmpl $0, %1\n"
		    "\tje fault_insn\n"
		    : : "c" (page), "m" (quit) : "rax", "cc", "memory");
}

static void *
target (void *arg)
{
  target_tid = GetCurrentThreadId ();
  ready = 1;
  fault_loop ();
  return NULL;
}

static void
scenario (void)
{
  pthread_t t;
  long end = now_ms () + 35000;
  int timeouts = 0;

  page = VirtualAlloc (NULL, 4096, MEM_COMMIT | MEM_RESERVE, PAGE_NOACCESS);
  signal (SIGUSR1, on_signal);
  AddVectoredExceptionHandler (1, app_handler);
  if (!page || pthread_create (&t, NULL, target, NULL)
      || !wait_for (&ready, 1, 3000))
    _exit (2);
  usleep (100000);

  for (int i = 0; i < SIGNALS && timeouts < 3 && now_ms () < end; ++i)
    {
      LONG before = handled;

      st->sent = i + 1;
      pthread_kill (t, SIGUSR1);
      if (!wait_for (&handled, before + 1, 3000))
	{
	  ++timeouts;
	  continue;
	}
      timeouts = 0;
      st->delivered++;
    }
  quit = 1;
  pthread_join (t, NULL);
  st->done = 1;
}

int
main (void)
{
  int status, hang, pass;

  print_runtime ("p-fault");
  st = shared_page ();
  hang = run_child (scenario, &status, 40000);
  pass = !hang && status == 0 && st->done && st->delivered == SIGNALS;
  printf ("RESULT p-fault fault-loop %s %sstatus=0x%x sent=%ld "
	  "delivered=%ld/%d undelivered=%ld faults=%ld faults_with_tf=%ld winexit=0x%lx\n",
	  pass ? "PASS" : "FAIL", hang ? "HANG " : "", status, (long) st->sent,
	  (long) st->delivered, SIGNALS,
	  (long) (st->sent - st->delivered), (long) st->faults, (long) st->faults_tf,
	  (unsigned long) last_winexit);
  return pass ? 0 : 1;
}
