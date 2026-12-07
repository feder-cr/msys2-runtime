/* Check that a signal whose single-step wait times out because the target
   has not stepped yet does not leave the trap flag set in the target.

   interrupt_now() sets TF in the context of the target, resumes it and waits
   10 ms for the step.  The test hook (see singlestep-common.h) adds one
   suspension, so that the resume leaves the target suspended and the wait
   times out.  The target is still suspended afterwards: if TF is still set in
   its context, its next instruction raises STATUS_SINGLE_STEP with nothing
   left to handle it.

   This file is part of Cygwin.

   This software is a copyrighted work licensed under the terms of the
   Cygwin license.  Please consult the file "CYGWIN_LICENSE" for details. */

#include "singlestep-common.h"

#define TRAP_FLAG 0x100

static void
scenario (int fd)
{
  pthread_t t;
  HANDLE h;
  CONTEXT ctx;
  char val[32];
  DWORD prev;
  int tf, ok = 1;

  if (!ss_start_target (&t))
    ss_report (fd, 0, "cannot start the target thread\n");
  h = OpenThread (THREAD_ALL_ACCESS, FALSE, ss_tid);
  if (!h)
    ss_report (fd, 0, "OpenThread failed: %u\n", (unsigned) GetLastError ());

  pthread_kill (t, SIGUSR1);

  /* The attempt is over when interrupt_now() reports the timeout.  */
  if (!ss_wait_env ("CYGWIN_TEST_SINGLESTEP_TIMEOUT", val, sizeof val)
      || !GetEnvironmentVariableA ("CYGWIN_TEST_SINGLESTEP_HOOK", NULL, 0))
    ss_report (fd, 0, "the hook or the timeout did not run\n");
  fprintf (stderr, "the hook and the timeout ran\n");

  /* Take our own suspension, to look at a target that stays put.  The hook's
     one is still on it.  */
  prev = SuspendThread (h);
  if (prev == 0 || prev == (DWORD) -1)
    ss_report (fd, 0, "the target was not left suspended (%u)\n",
	       (unsigned) prev);
  ctx.ContextFlags = CONTEXT_CONTROL;
  if (!GetThreadContext (h, &ctx))
    ss_report (fd, 0, "GetThreadContext failed: %u\n",
	       (unsigned) GetLastError ());
  tf = (ctx.EFlags & TRAP_FLAG) != 0;
  fprintf (stderr, "target EFlags 0x%x, TF %s\n", (unsigned) ctx.EFlags,
	   tf ? "set" : "clear");
  if (tf)
    {
      ok = 0;
      ctx.EFlags &= ~TRAP_FLAG; /* so that it does not die when resumed */
      SetThreadContext (h, &ctx);
    }
  ResumeThread (h); /* ours */
  ResumeThread (h); /* the hook's */

  if (!ss_wait_flag (&ss_signaled))
    ss_report (fd, 0, "the signal was not delivered\n");
  pthread_join (t, NULL);
  if (!ok)
    ss_report (fd, 0, "TF is still set in the target after the timeout\n");
  ss_report (fd, 1, "TF is not left set in the target, signal delivered\n");
}

int
main (int argc, char **argv)
{
  return ss_main (argc, argv, "singlestep-timeout", "timeout", scenario);
}
