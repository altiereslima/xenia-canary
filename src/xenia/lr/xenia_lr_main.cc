/**
 * xenia_lr — Xenia run for the libretro bridge (lr_shm.h): no window, no
 * sound device and no controllers of its own. Started by xbox360_libretro.dll
 * with --target=<game> --lr=<token> --lrpid=<front end's process>; the guest
 * output goes to the shared block at each refresh (read back from the GPU),
 * the sound is mixed to 48 kHz stereo into it, and the controllers come from
 * it. It ends with the front end's process (and the DLL's job object).
 */

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "xenia/apu/audio_driver.h"
#include "xenia/apu/audio_system.h"
#include "xenia/apu/conversion.h"
#include "xenia/apu/pacing_audio_driver.h"
#include "xenia/base/console_app_main.h"
#include "xenia/base/cvar.h"
#include "xenia/base/logging.h"
#include "xenia/base/platform_amd64.h"
#include "xenia/base/threading.h"
#include "xenia/config.h"
#include "xenia/emulator.h"
#include "xenia/gpu/d3d12/d3d12_graphics_system.h"
#include "xenia/gpu/graphics_system.h"
#include "xenia/gpu/vulkan/vulkan_graphics_system.h"
#include "xenia/hid/input_driver.h"
#include "xenia/kernel/kernel_flags.h"
#include "xenia/kernel/xam/profile_manager.h"
#include "xenia/kernel/xam/xam_module.h"
#include "xenia/kernel/xam/xam_state.h"
#include "xenia/lr/lr_shm.h"
#include "xenia/ui/presenter.h"
#include "xenia/ui/virtual_key.h"
#include "xenia/vfs/devices/host_path_device.h"

DEFINE_transient_path(target, "", "The game to run.", "LR");
DEFINE_transient_string(lr, "", "The libretro bridge's shared block token.",
                        "LR");
DEFINE_transient_string(lrpid, "", "The front end's process id.", "LR");
DEFINE_string(gpu, "any", "Graphics system. Use: [any, d3d12, vulkan]", "GPU");
DEFINE_path(storage_root, "", "Root path for persistent internal data.",
            "Storage");
DEFINE_bool(mount_cache, true, "Enable cache mount", "Storage");

namespace xe {
namespace lr {

static LrShm* g_sh = nullptr;
static HANDLE g_ev = nullptr;

// ------------------------------------------------------------------ sound

// The guest's voices (each audio client a driver of its own) mixed onto one
// 48 kHz stereo timeline, played out into the block at the wall clock's pace.
class Mixer {
 public:
  static constexpr int64_t kRing = 16384;   // stereo frames
  static constexpr int64_t kLead = 1536;    // a new voice starts this far ahead

  static Mixer& Get() {
    static Mixer m;
    return m;
  }

  void Start() {
    std::thread([this]() { Loop(); }).detach();
  }

  void SetHeld(bool held) { held_.store(held); }

  // n stereo frames (interleaved) at the voice's cursor.
  void Add(int64_t& cursor, const float* lr, int64_t n) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cursor < out_pos_ + 256 || cursor > out_pos_ + kRing / 2) {
      cursor = out_pos_ + kLead;  // starting, or fell behind / too far ahead
    }
    for (int64_t i = 0; i < n; i++) {
      const size_t at = size_t((cursor + i) % kRing) * 2;
      acc_[at] += lr[i * 2];
      acc_[at + 1] += lr[i * 2 + 1];
    }
    cursor += n;
  }

 private:
  Mixer() : acc_(size_t(kRing) * 2, 0.0f) {}

  void Loop() {
    xe::threading::set_name("LR Mixer");
    using clock = std::chrono::steady_clock;
    auto t0 = clock::now();
    int64_t base = 0;
    std::vector<int16_t> out(256 * 2);
    for (;;) {
      std::this_thread::sleep_for(std::chrono::milliseconds(4));
      if (held_.load()) {
        // the game paused: the clock with it
        t0 = clock::now();
        std::lock_guard<std::mutex> lock(mutex_);
        base = out_pos_;
        continue;
      }
      const int64_t target =
          base + std::chrono::duration_cast<std::chrono::microseconds>(
                     clock::now() - t0)
                         .count() *
                     48 / 1000;
      std::lock_guard<std::mutex> lock(mutex_);
      if (target - out_pos_ > 4800) {
        // far behind (a stall): skip to now
        for (int64_t p = out_pos_; p < target - 256; p++) {
          const size_t at = size_t(p % kRing) * 2;
          acc_[at] = acc_[at + 1] = 0.0f;
        }
        out_pos_ = target - 256;
      }
      while (out_pos_ + 256 <= target) {
        for (int i = 0; i < 256; i++) {
          const size_t at = size_t((out_pos_ + i) % kRing) * 2;
          for (int c = 0; c < 2; c++) {
            float v = acc_[at + c] * 32767.0f;
            v = v > 32767.0f ? 32767.0f : v < -32768.0f ? -32768.0f : v;
            out[i * 2 + c] = int16_t(v);
            acc_[at + c] = 0.0f;
          }
        }
        out_pos_ += 256;
        Publish(out.data(), 256);
      }
    }
  }

  static void Publish(const int16_t* lr, int n) {
    if (!g_sh) {
      return;
    }
    const int64_t head = g_sh->a_head, tail = g_sh->a_tail;
    int64_t room = int64_t(LR_AUDIO_FRAMES) - (head - tail);
    if (room <= 0) {
      return;
    }
    if (n > room) {
      n = int(room);
    }
    for (int k = 0; k < n; k++) {
      const uint32_t at = uint32_t((head + k) % LR_AUDIO_FRAMES) * 2;
      g_sh->audio[at] = lr[k * 2];
      g_sh->audio[at + 1] = lr[k * 2 + 1];
    }
    MemoryBarrier();
    InterlockedExchange64((volatile LONG64*)&g_sh->a_head, head + n);
  }

  std::mutex mutex_;
  std::vector<float> acc_;
  int64_t out_pos_ = 0;
  std::atomic<bool> held_{false};
};

class LrAudioDriver : public apu::AudioDriver {
 public:
  // A guest audio client's (6 channels, big-endian, channel after channel),
  // released at once (the audio worker paces those), or a media player's
  // (interleaved little-endian at its own rate, paced here).
  LrAudioDriver(xe::threading::Semaphore* semaphore, uint32_t frequency,
                uint32_t channels, bool conversion, bool paced)
      : semaphore_(semaphore),
        frequency_(frequency),
        channels_(channels),
        conversion_(conversion) {
    channel_samples_ = conversion ? kChannelSamplesDefault
                                  : kFrameSamplesMax / std::max(1u, channels);
    if (paced) {
      pacer_ = std::make_unique<apu::PacingAudioDriver>(semaphore, frequency,
                                                        channel_samples_);
    }
    stereo_.resize(size_t(channel_samples_) * 2);
    resampled_.resize(size_t(channel_samples_) * 2 * 4 + 16);
  }
  ~LrAudioDriver() override = default;

  bool Initialize() override { return !pacer_ || pacer_->Initialize(); }
  void Shutdown() override {
    if (pacer_) {
      pacer_->Shutdown();
    }
  }
  void Pause() override {
    if (pacer_) {
      pacer_->Pause();
    }
  }
  void Resume() override {
    if (pacer_) {
      pacer_->Resume();
    }
  }
  void SetVolume(float volume) override { volume_ = volume; }

  void SubmitFrame(float* samples) override {
    const uint32_t n = channel_samples_;
    float* lr = stereo_.data();
    if (conversion_) {
      apu::conversion::sequential_6_BE_to_interleaved_2_LE(lr, samples, n);
    } else if (channels_ == 1) {
      for (uint32_t i = 0; i < n; i++) {
        lr[i * 2] = lr[i * 2 + 1] = samples[i];
      }
    } else if (channels_ == 2) {
      std::memcpy(lr, samples, sizeof(float) * n * 2);
    } else {
      // FL FR C LFE BL BR (or more) down to two
      for (uint32_t i = 0; i < n; i++) {
        const float* s = samples + size_t(i) * channels_;
        const float c = channels_ > 2 ? s[2] * 0.5f : 0.0f;
        const float bl = channels_ > 4 ? s[4] : 0.0f;
        const float br = channels_ > 5 ? s[5] : 0.0f;
        lr[i * 2] = (s[0] + bl + c) * 0.4f;
        lr[i * 2 + 1] = (s[1] + br + c) * 0.4f;
      }
    }
    if (volume_ != 1.0f) {
      for (uint32_t i = 0; i < n * 2; i++) {
        lr[i] *= volume_;
      }
    }
    if (frequency_ == 48000 || !frequency_) {
      Mixer::Get().Add(cursor_, lr, n);
    } else {
      // linear, to 48 kHz
      const double step = double(frequency_) / 48000.0;
      int64_t out = 0;
      const size_t cap = resampled_.size() / 2;
      while (phase_ < double(n) && size_t(out) < cap) {
        const uint32_t i = uint32_t(phase_);
        const float f = float(phase_ - i);
        const float* a = i == 0 ? last_ : lr + (i - 1) * 2;
        const float* b = lr + i * 2;
        resampled_[out * 2] = a[0] + (b[0] - a[0]) * f;
        resampled_[out * 2 + 1] = a[1] + (b[1] - a[1]) * f;
        out++;
        phase_ += step;
      }
      phase_ -= double(n);
      last_[0] = lr[(n - 1) * 2];
      last_[1] = lr[(n - 1) * 2 + 1];
      Mixer::Get().Add(cursor_, resampled_.data(), out);
    }
    if (pacer_) {
      pacer_->SubmitFrame(samples);
    } else if (semaphore_) {
      semaphore_->Release(1, nullptr);
    }
  }

 private:
  xe::threading::Semaphore* semaphore_;
  uint32_t frequency_, channels_, channel_samples_;
  bool conversion_;
  float volume_ = 1.0f;
  int64_t cursor_ = 0;
  double phase_ = 0.0;
  float last_[2] = {0.0f, 0.0f};
  std::vector<float> stereo_, resampled_;
  std::unique_ptr<apu::PacingAudioDriver> pacer_;
};

class LrAudioSystem : public apu::AudioSystem {
 public:
  explicit LrAudioSystem(cpu::Processor* processor)
      : AudioSystem(processor) {}
  std::string name() const override { return "libretro"; }
  X_STATUS CreateDriver(size_t index, xe::threading::Semaphore* semaphore,
                        apu::AudioDriver** out_driver) override {
    *out_driver = new LrAudioDriver(semaphore, 48000, 6, true, false);
    return X_STATUS_SUCCESS;
  }
  apu::AudioDriver* CreateDriver(xe::threading::Semaphore* semaphore,
                                 uint32_t frequency, uint32_t channels,
                                 bool need_format_conversion) override {
    if (!channels || channels > apu::AudioDriver::kFrameSamplesMax) {
      return nullptr;
    }
    return new LrAudioDriver(semaphore, frequency, need_format_conversion ? 6 : channels,
                             need_format_conversion, true);
  }
};

// ------------------------------------------------------------- controllers

class LrInputDriver : public hid::InputDriver {
 public:
  LrInputDriver() : InputDriver(nullptr, 0) {}
  X_STATUS Setup() override { return X_STATUS_SUCCESS; }

  X_RESULT GetCapabilities(uint32_t user_index, uint32_t flags,
                           hid::X_INPUT_CAPABILITIES* out_caps) override {
    if (user_index >= 4 || !out_caps) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    if (!Connected(user_index)) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    std::memset(out_caps, 0, sizeof(*out_caps));
    out_caps->type = 0x01;      // XINPUT_DEVTYPE_GAMEPAD
    out_caps->sub_type = 0x01;  // XINPUT_DEVSUBTYPE_GAMEPAD
    out_caps->flags = 0;
    out_caps->gamepad.buttons = 0xF3FF;
    out_caps->gamepad.left_trigger = 0xFF;
    out_caps->gamepad.right_trigger = 0xFF;
    out_caps->gamepad.thumb_lx = int16_t(0xFFC0);
    out_caps->gamepad.thumb_ly = int16_t(0xFFC0);
    out_caps->gamepad.thumb_rx = int16_t(0xFFC0);
    out_caps->gamepad.thumb_ry = int16_t(0xFFC0);
    out_caps->vibration.left_motor_speed = 0xFFFF;
    out_caps->vibration.right_motor_speed = 0xFFFF;
    return X_ERROR_SUCCESS;
  }

  X_RESULT GetState(uint32_t user_index,
                    hid::X_INPUT_STATE* out_state) override {
    if (user_index >= 4) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    if (!Connected(user_index)) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    hid::X_INPUT_GAMEPAD pad;
    Read(user_index, pad);
    if (std::memcmp(&pad, &last_[user_index], sizeof(pad))) {
      last_[user_index] = pad;
      packet_[user_index]++;
    }
    if (out_state) {
      out_state->packet_number = packet_[user_index];
      out_state->gamepad = pad;
    }
    return X_ERROR_SUCCESS;
  }

  X_RESULT SetState(uint32_t user_index,
                    hid::X_INPUT_VIBRATION* vibration) override {
    if (user_index >= 4) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    if (!Connected(user_index)) {
      return X_ERROR_DEVICE_NOT_CONNECTED;
    }
    if (vibration && g_sh) {
      g_sh->rumble[user_index][0] = vibration->left_motor_speed;
      g_sh->rumble[user_index][1] = vibration->right_motor_speed;
    }
    return X_ERROR_SUCCESS;
  }

  // As the SDL driver makes them: a key down/up for each button, trigger
  // and stick direction that changes, repeating while held.
  X_RESULT GetKeystroke(uint32_t users, uint32_t flags,
                        hid::X_INPUT_KEYSTROKE* out_keystroke) override {
    const bool user_any = users == 0xFF;
    if (users >= 4 && !user_any) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    if (!out_keystroke) {
      return X_ERROR_BAD_ARGUMENTS;
    }
    static constexpr ui::VirtualKey kVk[34] = {
        ui::VirtualKey::kXInputPadDpadUp,
        ui::VirtualKey::kXInputPadDpadDown,
        ui::VirtualKey::kXInputPadDpadLeft,
        ui::VirtualKey::kXInputPadDpadRight,
        ui::VirtualKey::kXInputPadStart,
        ui::VirtualKey::kXInputPadBack,
        ui::VirtualKey::kXInputPadLThumbPress,
        ui::VirtualKey::kXInputPadRThumbPress,
        ui::VirtualKey::kXInputPadLShoulder,
        ui::VirtualKey::kXInputPadRShoulder,
        ui::VirtualKey::kXInputPadGuide,
        ui::VirtualKey::kNone,
        ui::VirtualKey::kXInputPadA,
        ui::VirtualKey::kXInputPadB,
        ui::VirtualKey::kXInputPadX,
        ui::VirtualKey::kXInputPadY,
        ui::VirtualKey::kXInputPadLTrigger,
        ui::VirtualKey::kXInputPadRTrigger,
        ui::VirtualKey::kXInputPadLThumbUp,
        ui::VirtualKey::kXInputPadLThumbDown,
        ui::VirtualKey::kXInputPadLThumbRight,
        ui::VirtualKey::kXInputPadLThumbLeft,
        ui::VirtualKey::kXInputPadLThumbUpLeft,
        ui::VirtualKey::kXInputPadLThumbUpRight,
        ui::VirtualKey::kXInputPadLThumbDownRight,
        ui::VirtualKey::kXInputPadLThumbDownLeft,
        ui::VirtualKey::kXInputPadRThumbUp,
        ui::VirtualKey::kXInputPadRThumbDown,
        ui::VirtualKey::kXInputPadRThumbRight,
        ui::VirtualKey::kXInputPadRThumbLeft,
        ui::VirtualKey::kXInputPadRThumbUpLeft,
        ui::VirtualKey::kXInputPadRThumbUpRight,
        ui::VirtualKey::kXInputPadRThumbDownRight,
        ui::VirtualKey::kXInputPadRThumbDownLeft,
    };
    const uint64_t now = GetTickCount64();
    for (uint32_t u = user_any ? 0 : users; u < (user_any ? 4u : users + 1);
         u++) {
      if (!Connected(u)) {
        if (user_any) {
          continue;
        }
        return X_ERROR_DEVICE_NOT_CONNECTED;
      }
      hid::X_INPUT_GAMEPAD pad;
      Read(u, pad);
      const uint64_t cur = uint64_t(uint16_t(pad.buttons)) | Keyfield(pad);
      Keys& k = keys_[u];
      if (k.repeat == 1 && now > k.repeat_time + 400) {
        k.repeat = 2;
      }
      if (k.repeat == 2 && now > k.repeat_time + 100) {
        k.repeat_time = now;
        out_keystroke->virtual_key = uint16_t(kVk[k.repeat_idx]);
        out_keystroke->unicode = 0;
        out_keystroke->user_index = uint8_t(u);
        out_keystroke->hid_code = 0;
        out_keystroke->flags = 0x0001 | 0x0004;  // KEYDOWN | REPEAT
        return X_ERROR_SUCCESS;
      }
      const uint64_t changed = cur ^ k.buttons;
      if (!changed) {
        continue;
      }
      for (int pass = 0; pass < 2; pass++) {
        for (uint8_t i = 0; i < 34; i++) {
          const uint64_t bit = uint64_t(1) << i;
          if (!(changed & bit) || kVk[i] == ui::VirtualKey::kNone) {
            continue;
          }
          const bool down = (cur & bit) != 0;
          out_keystroke->virtual_key = uint16_t(kVk[i]);
          out_keystroke->unicode = 0;
          out_keystroke->user_index = uint8_t(u);
          out_keystroke->hid_code = 0;
          if (pass == 0 && !down) {
            out_keystroke->flags = 0x0002;  // KEYUP
            k.buttons &= ~bit;
            k.repeat = 0;
            return X_ERROR_SUCCESS;
          }
          if (pass == 1 && down) {
            out_keystroke->flags = 0x0001;  // KEYDOWN
            k.buttons |= bit;
            k.repeat = 1;
            k.repeat_idx = i;
            k.repeat_time = now;
            return X_ERROR_SUCCESS;
          }
        }
      }
    }
    return X_ERROR_EMPTY;
  }

  hid::InputType GetInputType() const override {
    return hid::InputType::Controller;
  }

 private:
  struct Keys {
    uint64_t buttons = 0;
    int repeat = 0;
    uint8_t repeat_idx = 0;
    uint64_t repeat_time = 0;
  };

  static bool Connected(uint32_t u) {
    return g_sh && (g_sh->pads_connected & (1u << u));
  }

  static void Read(uint32_t u, hid::X_INPUT_GAMEPAD& pad) {
    const LrPad& p = g_sh->pad[u];
    pad.buttons = p.buttons;
    pad.left_trigger = p.analog[6];
    pad.right_trigger = p.analog[7];
    pad.thumb_lx = p.lx;
    pad.thumb_ly = p.ly;
    pad.thumb_rx = p.rx;
    pad.thumb_ry = p.ry;
  }

  static uint64_t Keyfield(const hid::X_INPUT_GAMEPAD& g) {
    constexpr int kTrig = 30, kThumb = 16384;
    uint64_t f = 0;
    f |= uint64_t(g.left_trigger > kTrig) << 16;
    f |= uint64_t(g.right_trigger > kTrig) << 17;
    int16_t x = g.thumb_lx, y = g.thumb_ly;
    for (int i = 0; i <= 8; i += 8) {
      uint64_t u = y > kThumb, d = y < -kThumb, r = x > kThumb, l = x < -kThumb;
      if (u && l) {
        u = l = 0;
        f |= uint64_t(1) << (22 + i);
      }
      if (u && r) {
        u = r = 0;
        f |= uint64_t(1) << (23 + i);
      }
      if (d && r) {
        d = r = 0;
        f |= uint64_t(1) << (24 + i);
      }
      if (d && l) {
        d = l = 0;
        f |= uint64_t(1) << (25 + i);
      }
      f |= u << (18 + i);
      f |= d << (19 + i);
      f |= r << (20 + i);
      f |= l << (21 + i);
      x = g.thumb_rx;
      y = g.thumb_ry;
    }
    return f;
  }

  hid::X_INPUT_GAMEPAD last_[4] = {};
  uint32_t packet_[4] = {};
  Keys keys_[4];
};

// ------------------------------------------------------------- pictures

static void Publish(const ui::RawImage& img) {
  if (!g_sh || !img.width || !img.height) {
    return;
  }
  uint32_t w = img.width, h = img.height;
  if (w > LR_MAX_W || h > LR_MAX_H) {
    return;
  }
  const int32_t latest = g_sh->latest;
  const unsigned i = latest < 0 ? 0u : unsigned(latest + 1) % LR_FRAMES;
  LrFrameHdr* fh = &g_sh->frame[i];
  InterlockedIncrement64((volatile LONG64*)&fh->seq);
  uint8_t* dst = lr_pixels(g_sh, i);
  for (uint32_t y = 0; y < h; y++) {
    const uint32_t* s =
        reinterpret_cast<const uint32_t*>(img.data.data() + y * img.stride);
    uint32_t* d = reinterpret_cast<uint32_t*>(dst + size_t(y) * w * 4);
    for (uint32_t x = 0; x < w; x++) {
      // R G B X in memory to B G R X (XRGB8888)
      const uint32_t v = s[x];
      d[x] = ((v & 0xFF) << 16) | (v & 0xFF00) | ((v >> 16) & 0xFF) |
             0xFF000000u;
    }
  }
  fh->w = w;
  fh->h = h;
  fh->pitch = w * 4;
  fh->have = 1;
  fh->aspect = float(w) / float(h);
  InterlockedIncrement64((volatile LONG64*)&fh->seq);
  InterlockedExchange((volatile LONG*)&g_sh->latest, LONG(i));
  InterlockedIncrement64((volatile LONG64*)&g_sh->pictures);
  if (g_sh->state == LR_BOOTING) {
    g_sh->state = LR_RUNNING;
  }
  if (g_ev) {
    SetEvent(g_ev);
  }
}

static void Stop(const std::string& why) {
  if (g_sh) {
    std::snprintf(g_sh->error, sizeof(g_sh->error), "%s", why.c_str());
    MemoryBarrier();
    g_sh->state = LR_STOPPED;
  }
  XELOGE("libretro bridge: {}", why);
}

[[noreturn]] static void Leave(int code) {
  xe::FlushLog();
  TerminateProcess(GetCurrentProcess(), UINT(code));
  std::quick_exit(code);
}

static std::unique_ptr<gpu::GraphicsSystem> CreateGraphicsSystem() {
  if (cvars::gpu != "vulkan" && gpu::d3d12::D3D12GraphicsSystem::IsAvailable()) {
    return std::make_unique<gpu::d3d12::D3D12GraphicsSystem>();
  }
  return std::make_unique<gpu::vulkan::VulkanGraphicsSystem>();
}

static void MountHost(Emulator* emu, const char* dev, const char* link,
                      const char* dir) {
  auto device = std::make_unique<xe::vfs::HostPathDevice>(
      dev, emu->storage_root() / dir, false);
  if (!device->Initialize()) {
    XELOGE("Unable to scan {} path", dir);
    return;
  }
  if (emu->file_system()->RegisterDevice(std::move(device))) {
    emu->file_system()->RegisterSymbolicLink(link, dev);
  }
}

int Main(const std::vector<std::string>& args) {
  // the block
  if (cvars::lr.empty()) {
    return 2;
  }
  char name[160];
  std::snprintf(name, sizeof(name), LR_SHM_FMT, cvars::lr.c_str());
  HANDLE map = OpenFileMappingA(FILE_MAP_ALL_ACCESS, FALSE, name);
  g_sh = map ? (LrShm*)MapViewOfFile(map, FILE_MAP_ALL_ACCESS, 0, 0, 0)
             : nullptr;
  if (!g_sh || g_sh->magic != LR_SHM_MAGIC ||
      g_sh->version != LR_SHM_VERSION) {
    return 2;
  }
  std::snprintf(name, sizeof(name), LR_EVENT_FMT, cvars::lr.c_str());
  g_ev = OpenEventA(EVENT_MODIFY_STATE, FALSE, name);
  const DWORD parent_pid =
      cvars::lrpid.empty() ? g_sh->dll_pid
                           : DWORD(std::strtoul(cvars::lrpid.c_str(), nullptr, 10));
  HANDLE parent = OpenProcess(SYNCHRONIZE, FALSE, parent_pid);
  g_sh->run_pid = GetCurrentProcessId();
  g_sh->state = LR_BOOTING;
  g_sh->error[0] = 0;
  const int64_t seen_cmd0 = g_sh->cmd_seq;

  std::filesystem::path storage_root = cvars::storage_root;
  if (storage_root.empty()) {
    storage_root = xe::filesystem::GetExecutableFolder();
  }
  storage_root = std::filesystem::absolute(storage_root);
  std::filesystem::create_directories(storage_root);
  config::SetupConfig(storage_root);
  amd64::InitFeatureFlags();
  // no interface of its own: prompts take their defaults
  cvars::headless = true;
  XELOGI("libretro bridge: block {}, storage {}", cvars::lr, storage_root);

  const auto content_root = storage_root / "content";
  const auto cache_root = storage_root / "cache_host";
  auto emulator =
      std::make_unique<Emulator>("", storage_root, content_root, cache_root);
  X_STATUS result = emulator->Setup(
      nullptr, nullptr, true, true,
      [](cpu::Processor* p) -> std::unique_ptr<apu::AudioSystem> {
        return std::make_unique<LrAudioSystem>(p);
      },
      CreateGraphicsSystem,
      [](ui::Window*) {
        std::vector<std::unique_ptr<hid::InputDriver>> drivers;
        drivers.emplace_back(std::make_unique<LrInputDriver>());
        return drivers;
      });
  if (XFAILED(result)) {
    Stop(fmt::format(
        "O emulador não iniciou (0x{:08X}). A placa de vídeo precisa de "
        "Direct3D 12 ou Vulkan.",
        result));
    Leave(3);
  }
  Mixer::Get().Start();
  auto* profiles = emulator->kernel_state()->xam_state()->profile_manager();
  if (!profiles->IsAnyProfileSignedIn()) {
    const auto* accounts = profiles->GetAccounts();
    if (!accounts->empty()) {
      profiles->Login(accounts->begin()->first);
    } else if (!profiles->CreateProfile("Player", true)) {
      XELOGW("libretro bridge: could not initialize a local profile");
    }
  }
  if (cvars::mount_cache) {
    MountHost(emulator.get(), "\\CACHE0", "cache0:", "cache0");
    MountHost(emulator.get(), "\\CACHE1", "cache1:", "cache1");
    MountHost(emulator.get(), "\\CACHE", "cache:", "cache");
  }

  const std::filesystem::path target = cvars::target;
  if (target.empty() || !std::filesystem::exists(target)) {
    Stop("O jogo não foi encontrado.");
    Leave(4);
  }
  result = emulator->LaunchPath(std::filesystem::absolute(target));
  if (XFAILED(result)) {
    Stop(fmt::format("O jogo não abriu (0x{:08X}).", result));
    Leave(5);
  }
  if (auto xam = emulator->kernel_state()
                     ->GetKernelModule<kernel::xam::XamModule>("xam.xex")) {
    xam->LoadLoaderData();
  }

  ui::Presenter* presenter = emulator->graphics_system()
                                 ? emulator->graphics_system()->presenter()
                                 : nullptr;
  uint64_t seen = 0, last_parent_check = 0;
  int64_t seen_cmd = seen_cmd0;
  bool held = false;
  ui::RawImage image;
  for (;;) {
    if (presenter) {
      const uint64_t count = presenter->WaitForGuestOutputRefresh(seen, 16);
      if (count != seen) {
        seen = count;
        if (presenter->CaptureGuestOutput(image)) {
          Publish(image);
        }
      }
    } else {
      Sleep(16);
    }
    const uint64_t now = GetTickCount64();
    if (now - last_parent_check >= 100) {
      last_parent_check = now;
      if (parent && WaitForSingleObject(parent, 0) == WAIT_OBJECT_0) {
        Leave(0);
      }
      if (!emulator->is_title_open() && g_sh->state == LR_RUNNING) {
        Stop("O jogo terminou.");
      }
    }
    // the front end stopped calling (its menu): the game holds
    const int64_t hb = g_sh->heartbeat_ms;
    const bool want = g_sh->paused || (hb > 0 && int64_t(now) - hb > 250);
    if (want != held) {
      held = want;
      Mixer::Get().SetHeld(held);
      if (held) {
        emulator->Pause();
      } else {
        emulator->Resume();
      }
    }
    if (g_sh->cmd_seq != seen_cmd) {
      seen_cmd = g_sh->cmd_seq;
      const int cmd = g_sh->cmd;
      g_sh->cmd_result = cmd == LR_CMD_QUIT ? 0 : 1;
      MemoryBarrier();
      InterlockedExchange64((volatile LONG64*)&g_sh->cmd_done, seen_cmd);
      if (cmd == LR_CMD_QUIT) {
        Leave(0);
      }
    }
  }
}

}  // namespace lr
}  // namespace xe

XE_DEFINE_CONSOLE_APP("xenia-lr", xe::lr::Main, "[target]", "target");
