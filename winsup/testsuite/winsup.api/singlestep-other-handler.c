/* Check that a signal is still delivered to a thread that runs only its own
   code when another vectored exception handler consumes the single step of
   interrupt_now().

   interrupt_now() sets TF in the context of the target, resumes it and waits
   for the single step to be reported by Cygwin's own vectored exception
   handler.  A vectored exception handler registered ahead of Cygwin's (first
   argument 1 of AddVectoredExceptionHandler) sees the exception first.  Here
   it clears TF in the context and resumes the thread with
   EXCEPTION_CONTINUE_EXECUTION, so Cygwin's handler never sees the step.  The
   target keeps running, so the single step must not stay armed: the signal
   must still be delivered, although the target never enters the Cygwin DLL or
   any other DLL.

   The test skips (exit status 77) if the other handler did not consume a
   single step, and on targets other than x86_64.

   This file is part of Cygwin.

   This software is a copyrighted work licensed under the terms of the
   Cygwin license.  Please consult the file "CYGWIN_LICENSE" for details. */

#ifndef __x86_64__

int
main (void)
{
  return 77;
}

#else

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>
#include <windows.h>

#define TRAP_FLAG 0x100

/* Upper bound of the spin in main, in iterations of a volatile increment.
   Assumed to be worth about 10 seconds or more.  */
#define SPIN_LIMIT 6000000000ULL

static volatile DWORD main_tid;
static volatile LONG eaten;
static volatile int spinning;
static volatile sig_atomic_t delivered;
static volatile unsigned long long spin;
static pthread_t main_thread;

/* Registered ahead of Cygwin's handler: consumes the first single step of
   the main thread.  */
static LONG CALLBACK
eater (EXCEPTION_POINTERS *ep)
{
  if (ep->ExceptionRecord->ExceptionCode == (DWORD) STATUS_SINGLE_STEP
      && GetCurrentThreadId () == main_tid
      && eaten == 0)
    {
      ep->ContextRecord->EFlags &= ~TRAP_FLAG;
      eaten++;
      return EXCEPTION_CONTINUE_EXECUTION;
    }
  return EXCEPTION_CONTINUE_SEARCH;
}

static void
handler (int sig)
{
  delivered = 1;
}

/* Sends the signal once main spins in its own code.  */
static void *
sender (void *arg)
{
  while (!spinning)
    usleep (1000);
  usleep (100000);
  pthread_kill (main_thread, SIGUSR1);
  return NULL;
}

int
main (void)
{
  struct sigaction sa;
  pthread_t t;

  main_thread = pthread_self ();
  main_tid = GetCurrentThreadId ();

  sa.sa_handler = handler;
  sigemptyset (&sa.sa_mask);
  sa.sa_flags = 0;
  if (sigaction (SIGUSR1, &sa, NULL) != 0)
    {
      fprintf (stderr, "FAIL: sigaction failed\n");
      return 1;
    }
  if (!AddVectoredExceptionHandler (1, eater))
    {
      fprintf (stderr, "FAIL: AddVectoredExceptionHandler failed\n");
      return 1;
    }
  if (pthread_create (&t, NULL, sender, NULL) != 0)
    {
      fprintf (stderr, "FAIL: pthread_create failed\n");
      return 1;
    }

  /* Only application code from here until the signal arrives: no call into
     the Cygwin DLL or into a Windows DLL.  */
  spinning = 1;
  while (!delivered && spin < SPIN_LIMIT)
    spin++;

  pthread_join (t, NULL);
  if (eaten == 0)
    {
      printf ("SKIP: the single step was not consumed by the other "
	      "handler\n");
      return 77;
    }
  if (!delivered)
    {
      fprintf (stderr, "FAIL: SIGUSR1 not delivered after another handler "
	       "consumed the single step\n");
      return 1;
    }
  printf ("PASS: SIGUSR1 delivered after another handler consumed the "
	  "single step\n");
  return 0;
}
#endif
