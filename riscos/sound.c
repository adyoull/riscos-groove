/* Groove - sound output through SharedSound.

   The engine runs in the Wimp task; the sound system wants data at
   interrupt time, when another task may be paged in. So the two meet in
   the RMA:

     task (null events)                       interrupt (SharedSound)
     gr_render_words() --> ring buffer in RMA --> handler.s, also in RMA
                           fill offset ->         <- play offset

   One writer per offset, each a single aligned word store, so no locks
   are needed. The ring holds RING_FRAMES of 16-bit stereo at 44.1 kHz;
   we keep TARGET frames queued: enough to ride out a busy desktop (a
   window being dragged, a Filer copy), small enough that a key press is
   heard promptly. SharedSound's fill routines resample to the output rate.

   With MWC (0.4.5), the rendering moves to a worker core: one thread,
   "Groove sound", keeps the ring topped up whether or not Groove has the
   desktop's attention, and core 0 is left for the windows. The engine and
   the song are shared, so they are guarded by one lock, which the main
   thread holds all the time it runs and lets go only in Wimp_Poll and while
   an error box is up (sound_unlock / sound_lock): the worker renders while
   Groove waits for the desktop, a chunk at a time. Without MWC, or with
   Groove$MWC set to 0, nothing changes: the main thread renders on its
   null events and on every return from the Wimp, as before.

   The real fix for latency and for single-tasking moments is to move the
   engine into a module (see the design doc); this file is the first step
   and its interface wouldn't change. */
#define _GNU_SOURCE                /* pthread_setname_np, on the host's tests */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <sched.h>
#include <kernel.h>
#include <swis.h>
#include "app.h"

#define RING_FRAMES  8192          /* 186 ms: the most we could ever queue */
#define TARGET       3072          /* 70 ms queued: the latency we aim for */

typedef struct
{
  uint32_t *start, *end;
  volatile uint32_t play;         /* byte offsets */
  volatile uint32_t fill;
  uint32_t acc;
  volatile uint32_t underruns;
} ring_block;

extern const char groove_handler[], groove_handler_end[];

#ifndef __riscos__
/* UnixLib 5.0.3.19's (pthread.h); the tests' fake RISC OS has them. */
int pthread_mwc_workers_np (void);
int pthread_attr_setmwc_np (pthread_attr_t *attr, int on);
#endif

static ring_block *ring;           /* in the RMA: block, then code, then buffer */
static int handler = -1;

static void *rma_claim (int size)
{
  void *p = NULL;
  if (_swix (OS_Module, _IN (0) | _IN (3) | _OUT (2), 6, size, &p))
    return NULL;
  return p;
}

static void rma_free (void *p)
{
  if (p)
    _swix (OS_Module, _IN (0) | _IN (2), 7, p);
}

int sound_init (void)
{
  int code = (int) (groove_handler_end - groove_handler);
  int size = sizeof (ring_block) + ((code + 15) & ~15) + RING_FRAMES * 4;
  char *base, *code_copy;
  _kernel_oserror *e;

  base = rma_claim (size);
  if (!base)
    {
      app_error ("Groove couldn't claim memory for its sound buffer.");
      return -1;
    }
  memset (base, 0, (size_t) size);
  /* RMA blocks are word-aligned, the block is a whole number of words and
     the code is padded to 16 bytes, so every part below is word-aligned. */
  ring = (void *) base;
  code_copy = base + sizeof (ring_block);
  ring->start = (void *) (code_copy + ((code + 15) & ~15));
  ring->end = ring->start + RING_FRAMES;
  memcpy (code_copy, groove_handler, (size_t) code);
  /* New code in memory: make sure the instruction cache sees it. */
  _swix (OS_SynchroniseCodeAreas, _INR (0, 2), 1, code_copy, code_copy + code - 4);

  /* R2 bit 0: use the type in R4; type 0: an immediate handler (called
     from the sound interrupt itself - ours only copies words). */
  e = _swix (SharedSound_InstallHandler, _INR (0, 4) | _OUT (0),
             code_copy, ring, 1, APP_NAME, 0, &handler);
  if (e)
    {
      handler = -1;
      rma_free (base);
      ring = NULL;
      app_error ("Groove needs the SharedSound module, and couldn't use it. "
                 "Check that !Boot loads it (it comes with RISC OS 5).");
      return -1;
    }
  /* Tell SharedSound our data is 44.1 kHz; it works out the step. */
  _swix (SharedSound_SampleRate, _INR (0, 1), handler, GR_RATE * 1024);
  startlog ("sound: handler %d, code copied to &%X (%d bytes), ring &%X", handler,
            (unsigned) (uintptr_t) code_copy, code, (unsigned) (uintptr_t) ring->start);
  return 0;
}

/* For the start-up log: is the handler being called? */
unsigned sound_played (void) { return ring ? ring->play : 0; }

int sound_latency (void)
{
  uint32_t size, used;
  if (!ring)
    return 0;
  size = RING_FRAMES * 4;
  used = (ring->fill + size - ring->play) % size;
  return (int) (used / 4);
}

unsigned sound_underruns (void)
{
  return ring ? ring->underruns : 0;
}

/* How hard rendering is working: over each half second of sound made,
   the time it took. Only if it's more than LOAD_MAX% of the half second
   and the sound waiting to be played has run low (it really can't keep
   up: the desktop would crawl and the sound break up) are the voices
   least missed let go (gr_gm_shed), and only a few. (0.4.2-test2 to
   test7 let 40% go at 60%, which on a Pi cut notes in a big score.) */
#define LOAD_WINDOW (GR_RATE / 2)
#define LOAD_MAX    85
#define LOW_WATER   (TARGET / 4)    /* frames waiting to play: running low */
#define FILL_MAX_CS 4               /* the longest one fill renders for */
#define CHUNK       512             /* frames rendered at a time */
#define WCHUNK      256             /* ... by the worker, holding the lock */
static int win_frames, win_cs;
/* Over a play, for the log: how hard rendering worked on average and at
   worst (per half second), and the most SoundFont voices sounding. */
static int was_playing, play_frames, play_cs, play_peak, play_voices, play_stolen;
/* Voices let go, for the main thread to log (the worker makes no file
   calls: they would wait for core 0). */
static int shed_pct, shed_before, shed_after, shed_noted;

static int now_cs (void)
{
  int t = 0;
  _swix (OS_ReadMonotonicTime, _OUT (0), &t);
  return t;
}

/* Render up to max frames (no more than TARGET queued) into the ring, for
   at most max_cs, keeping the load figures. Returns the frames still
   wanted. The ring's fill offset is stored after the sound it covers, with
   a barrier, so that the handler (on core 0) never plays a word that
   hasn't arrived. */
static int render_some (gr_engine *e, int max, int max_cs)
{
  uint32_t size, fill;
  int want, n, t0, t;
  want = TARGET - sound_latency ();
  if (want <= 0)
    return 0;
  if (want > max)
    want = max;
  size = RING_FRAMES * 4;
  fill = ring->fill;
  t0 = t = now_cs ();
  while (want > 0 && t - t0 < max_cs)
    {
      n = (int) ((size - fill) / 4);              /* room before the end */
      if (n > want)
        n = want;
      if (n > CHUNK)
        n = CHUNK;
      gr_render_words (e, ring->start + fill / 4, n);
      fill = (fill + (uint32_t) n * 4) % size;
      __atomic_store_n (&ring->fill, fill, __ATOMIC_RELEASE);   /* now visible */
      want -= n;
      win_frames += n;
      t = now_cs ();
    }
  win_cs += t - t0;
  if (gr_gm_voices () > play_voices)
    play_voices = gr_gm_voices ();
  if (win_frames >= LOAD_WINDOW)
    {
      if (was_playing)
        {
          int pct = win_cs * GR_RATE / win_frames;
          play_frames += win_frames;
          play_cs += win_cs;
          if (pct > play_peak)
            play_peak = pct;
        }
      /* (rendering took win_cs to make win_frames of sound) */
      if (win_cs * GR_RATE > LOAD_MAX * win_frames && sound_latency () < LOW_WATER)
        {
          shed_before = gr_gm_voices ();
          gr_gm_shed (80);
          shed_pct = win_cs * GR_RATE / win_frames;
          shed_after = gr_gm_voices ();
          shed_noted = 1;
        }
      win_frames = win_cs = 0;
    }
  return TARGET - sound_latency ();
}

/* The log lines, from the main thread. */
static void sound_log (gr_engine *e)
{
  static int logged_playing;       /* the main thread's own view */
  int playing = gr_playing (e);
  if (shed_noted)
    {
      shed_noted = 0;
      startlog ("sound: rendering %d%% of the time with %d SoundFont voices: down to %d",
                shed_pct, shed_before, shed_after);
    }
  if (logged_playing && !playing && play_frames > 0)
    {
      startlog ("sound: rendering took %d%% of the time playing (at worst %d%%), %d SoundFont voices at most, %d notes cut short, %u underruns so far",
                play_cs * 100 / (play_frames / (GR_RATE / 100)), play_peak, play_voices, gr_gm_stolen () - play_stolen, sound_underruns ());
      play_stolen = gr_gm_stolen ();
      play_frames = play_cs = play_peak = play_voices = 0;
    }
  logged_playing = playing;
}

/* ---- the worker core (MWC) ------------------------------------------------ */

static pthread_mutex_t eng_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_t worker;
static int worker_on;              /* set and cleared by the main thread only */
static int worker_stop;            /* read and written under eng_lock */
static char worker_why[64];

void sound_lock (void)
{
  if (worker_on)
    pthread_mutex_lock (&eng_lock);
}

void sound_unlock (void)
{
  if (worker_on)
    pthread_mutex_unlock (&eng_lock);
}

int sound_on_worker (void) { return worker_on; }

/* Is this the worker thread? (MIDI out, called while rendering, queues
   rather than making SWIs there.) */
static __thread int in_worker;    /* each thread its own (UnixLib 5.0.3.11+) */

int sound_in_worker (void)
{
  return in_worker;
}
const char *sound_where (void) { return worker_why; }

static void nap_ms (int ms)
{
  struct timespec ts;
  ts.tv_sec = 0;
  ts.tv_nsec = ms * 1000000L;
  nanosleep (&ts, NULL);
}

static void *sound_worker (void *arg)
{
  gr_engine *e = arg;
  in_worker = 1;
  for (;;)
    {
      int want = 0, busy;
      pthread_mutex_lock (&eng_lock);
      if (worker_stop)                 /* set under the lock (sound_stop) */
        {
          pthread_mutex_unlock (&eng_lock);
          break;
        }
      busy = gr_busy (e);
      if (busy)
        want = render_some (e, WCHUNK, FILL_MAX_CS);
      was_playing = gr_playing (e);
      pthread_mutex_unlock (&eng_lock);
      /* More to do: go straight round (the main thread can take the lock
         between chunks). Topped up: wait for a few ms of it to be played.
         Nothing sounding: look again in 10 ms. */
      if (!busy)
        nap_ms (10);
      else if (want < WCHUNK)
        nap_ms (3);
    }
  return NULL;
}

/* Is Groove$MWC 0 (spaces allowed)? */
static int mwc_refused (void)
{
  const char *v = getenv ("Groove$MWC");
  if (!v)
    return 0;
  while (*v == ' ')
    v++;
  if (*v != '0')
    return 0;
  v++;
  while (*v == ' ')
    v++;
  return *v == 0;
}

/* After sound_init, with the main thread about to run the desktop: start
   the worker if MWC has a core for it. Without one, sound_fill renders. */
void sound_start (gr_engine *e)
{
  pthread_attr_t attr;
  int workers = pthread_mwc_workers_np ();
  if (!ring)
    return;
  if (mwc_refused ())
    {
      snprintf (worker_why, sizeof worker_why, "on this core (Groove$MWC is 0)");
      startlog ("sound: rendered %s", worker_why);
      return;
    }
  if (workers <= 0)
    {
      snprintf (worker_why, sizeof worker_why, "on this core (MWC isn't loaded)");
      startlog ("sound: rendered %s", worker_why);
      return;
    }
  if (pthread_attr_init (&attr) != 0)
    return;
  pthread_attr_setmwc_np (&attr, 1);
  pthread_mutex_lock (&eng_lock);          /* the main thread holds it from now on */
  worker_stop = 0;
  worker_on = 1;
  if (pthread_create (&worker, &attr, sound_worker, e) != 0)
    {
      worker_on = 0;
      pthread_mutex_unlock (&eng_lock);
      pthread_attr_destroy (&attr);
      snprintf (worker_why, sizeof worker_why, "on this core (no thread)");
      startlog ("sound: rendered %s", worker_why);
      return;
    }
  pthread_attr_destroy (&attr);
  pthread_setname_np (worker, "Groove sound");
  {
    /* Ahead of other programs' bulk work on the workers (MWC 1.17 and
       later; refused before, which is harmless). */
    struct sched_param sp;
    memset (&sp, 0, sizeof sp);
    sp.sched_priority = 8;
    pthread_setschedparam (worker, SCHED_OTHER, &sp);
  }
  snprintf (worker_why, sizeof worker_why, "on another core (MWC, %d worker%s)",
            workers, workers == 1 ? "" : "s");
  startlog ("sound: rendered %s", worker_why);
}

/* At quit (and at exit): stop the worker before the engine or the ring
   goes. The main thread holds the lock, so it lets go to let the worker
   finish its chunk and see the stop. */
void sound_stop (void)
{
  if (!worker_on)
    return;
  worker_stop = 1;
  pthread_mutex_unlock (&eng_lock);
  pthread_join (worker, NULL);
  worker_on = 0;
}

/* Top the ring up to TARGET frames, rendering straight into it, a chunk at
   a time, stopping early if it's taking too long (the ring runs short
   rather than the desktop freezing). With the worker, only the log. */
void sound_fill (gr_engine *e)
{
  if (!ring)
    return;
  sound_log (e);
  if (worker_on)
    return;
  was_playing = gr_playing (e);
  /* With nothing to play, let the ring drain and the handler fill silence:
     no rendering at all while the desktop is idle. */
  if (!gr_busy (e))
    return;
  render_some (e, TARGET, FILL_MAX_CS);
}

void sound_close (void)
{
  sound_stop ();
  if (handler >= 0)
    _swix (SharedSound_RemoveHandler, _IN (0), handler);
  handler = -1;
  /* The handler is gone, so nothing reads the RMA block any more. */
  if (ring)
    rma_free (ring);
  ring = NULL;
}
