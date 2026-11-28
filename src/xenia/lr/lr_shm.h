/**
 * Xenia libretro bridge — the shared block between xbox360_libretro.dll (the
 * libretro core the front end loads) and xenia_lr.exe (the emulator, run as a
 * process of its own with no window and no sound device).
 *
 *   video  the guest output (BGRX), at most LR_MAX_W x LR_MAX_H, in
 *          LR_FRAMES buffers; `latest` the newest one's index. A buffer is
 *          written between two increments of its seq (odd while written).
 *   audio  48 kHz signed 16-bit stereo, a ring of LR_AUDIO_FRAMES frames.
 *   input  the four controllers as the DLL read them at its last retro_run,
 *          and the vibration the title asked for.
 *   ctl    the DLL's heartbeat (the run pauses when the front end stops
 *          calling) and commands.
 *
 * Same layout as xbased's bridge (xbox_libretro), another name and magic.
 */
#ifndef XENIA_LR_SHM_H_
#define XENIA_LR_SHM_H_

#include <stdint.h>

#define LR_SHM_MAGIC 0x524C4E58u /* "XNLR" */
#define LR_SHM_VERSION 1u
#define LR_SHM_FMT "Local\\xenia-lr-%s"
#define LR_EVENT_FMT "Local\\xenia-lr-%s-frame" /* set at each new picture */

#define LR_MAX_W 3840u
#define LR_MAX_H 2160u
#define LR_FRAMES 3u
#define LR_FRAME_BYTES ((uint64_t)LR_MAX_W * LR_MAX_H * 4u)
#define LR_AUDIO_FRAMES 32768u /* stereo frames (0.68 s) */

enum {
  LR_CMD_NONE = 0,
  LR_CMD_SAVE = 1, /* (not with Xenia) */
  LR_CMD_LOAD = 2, /* (not with Xenia) */
  LR_CMD_RESET = 3,
  LR_CMD_QUIT = 4,
};

enum { LR_BOOTING = 0, LR_RUNNING = 1, LR_STOPPED = -1 };

typedef struct LrPad {
  uint16_t buttons;  /* XINPUT_GAMEPAD_* */
  uint8_t analog[8]; /* [6] left trigger, [7] right trigger (0-255) */
  int16_t lx, ly, rx, ry; /* up is positive */
} LrPad;

typedef struct LrFrameHdr {
  volatile int64_t seq; /* odd while written */
  uint32_t w, h, pitch;
  uint32_t have;
  float aspect;
  uint32_t pad_;
} LrFrameHdr;

typedef struct LrShm {
  uint32_t magic, version;
  uint32_t dll_pid;
  volatile uint32_t run_pid;
  volatile int32_t state;
  char error[512];

  volatile int32_t latest;
  volatile int64_t pictures;
  LrFrameHdr frame[LR_FRAMES];

  volatile int64_t a_head, a_tail;
  int16_t audio[LR_AUDIO_FRAMES * 2];

  volatile int64_t heartbeat_ms;
  volatile uint32_t pads_connected;
  LrPad pad[4];
  volatile uint16_t rumble[4][2];

  volatile int32_t cmd;
  volatile int64_t cmd_seq, cmd_done;
  volatile int32_t cmd_result;
  char cmd_path[1024];

  volatile int64_t opt_seq;
  volatile int32_t paused;

  uint8_t pad_[4096];
} LrShm;

#define LR_PIXELS_OFFSET (((sizeof(LrShm) + 65535u) / 65536u) * 65536u)
#define LR_SHM_BYTES (LR_PIXELS_OFFSET + (uint64_t)LR_FRAMES * LR_FRAME_BYTES)

static inline uint8_t* lr_pixels(LrShm* s, unsigned i) {
  return (uint8_t*)s + LR_PIXELS_OFFSET + (uint64_t)i * LR_FRAME_BYTES;
}

#endif  // XENIA_LR_SHM_H_
