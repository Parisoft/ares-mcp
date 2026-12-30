#pragma once

#include <mcp/mcp.hpp>

namespace mcp {

// Drives the N64, Sega Mega Drive, and Neo Geo Pocket Color cores outside of
// any GUI.
//
// Replicates the load flows of desktop-ui/emulator/{nintendo-64,mega-drive,
// neo-geo-pocket-color}.cpp without any UI, then runs emulation on a dedicated
// thread paced to the system refresh rate. Video frames are captured via the
// Platform::video hook (using pitch-aware row copies), audio is mixed from all
// attached Node::Audio::Stream nodes resampled to 48 kHz, and the N64 core's
// built-in GDB remote-debug server (nall::GDB::server) remains available.

struct CoreHost {
  enum class System {
    None,
    N64,
    MegaDrive,
    NeoGeoPocketColor,
  };

  static auto systemId(System s) -> string;
  static auto systemDisplayName(System s) -> string;
  static auto parseSystem(const string& name) -> System;
  static auto detectSystem(const string& romPath) -> System;

  struct Options {
    string system{};              // "" or "auto" = detect from ROM extension
    string rom{};                 // path to the ROM
    string saveDir{"."};          // directory for saves / controller paks / states
    string region{};              // "" = auto-detect from ROM header
    string bios{};                // BIOS file path (required for NGPC; falls back to ARES_NGPC_BIOS)
    bool expansionPak = false;    // N64: 8MB Expansion Pak
    bool homebrew = false;        // N64: homebrew mode (emux extensions)
    bool deterministic = false;   // N64: deterministic entropy
    bool recompiler = true;       // N64: CPU/RSP recompiler
    bool gpu = false;             // N64: Vulkan/paraLLEl RDP rendering (needs a GPU)
    bool fastBoot = false;        // NGPC: skip BIOS boot animation
    bool tmss = false;            // Mega Drive: enable TMSS boot ROM
    string controllerType{"6-button"};  // Mega Drive: "6-button" or "3-button"
    bool gdb = false;             // N64: GDB remote debug server
    u32 gdbPort = 20000;
    bool awaitDebugger = false;   // N64: hold execution until a GDB client connects
  };

  struct LogLine {
    string channel;
    string message;
  };

  // --- lifecycle ---------------------------------------------------------
  auto load(const Options&) -> bool;
  auto power() -> void;
  auto unload() -> void;

  // --- frame loop ----------------------------------------------------------
  auto start() -> void;                 // begin the core thread
  auto stop() -> void;                  // stop the core thread
  auto pause() -> void;
  auto resume() -> void;
  auto paused() const -> bool { return _paused; }
  auto halted() const -> bool { return _system == System::N64 && nall::GDB::server.isHalted(); }
  auto sync() -> void;                  // wait until the in-flight frame (if any) completes
  auto runFrames(u32 frames) -> void;   // block until `frames` more frames run (or stopped)
  auto frames() const -> u64 { return _frameCount; }
  auto videoFrequency() const -> double { return _videoFrequency; }
  auto gameExited() const -> bool { return _gameExited; }

  // --- media ---------------------------------------------------------------
  auto screenshot(string path) -> bool;                  // last captured frame -> PNG
  auto startWavCapture(u32 seconds) -> bool;             // begin capturing `seconds` of audio
  auto finishWavCapture(string path) -> bool;            // wait for capture, encode -> WAV
  auto audioRate() const -> u32;

  // --- log -----------------------------------------------------------------
  auto logRead(u32 limit = 200, string filter = {}) -> std::vector<LogLine>;

  // --- save states -----------------------------------------------------------
  auto saveState(string path) -> bool;
  auto loadState(string path) -> bool;

  // --- info ------------------------------------------------------------------
  auto system() const -> System { return _system; }
  auto systemName() const -> string { return systemDisplayName(_system); }
  auto gameName() const -> string;
  auto region() const -> string { return _region; }
  auto gdbStatus() const -> string;
  auto running() const -> bool { return _running; }
  auto saveDir() const -> const string& { return options.saveDir; }
  auto lastError() const -> const string& { return _lastError; }

  // also echo log lines to stderr (CLI debugging aid)
  bool verboseLog = false;

  // core state (exposed for the MCP tool layer)
  ares::Node::System root{};
  std::shared_ptr<mia::Pak> game{};
  std::shared_ptr<mia::Pak> systemPak{};
  std::shared_ptr<mia::Pak> gamepad{};

  // --- controller input --------------------------------------------------------
  // Set button/axis state on a controller port (the core samples it whenever
  // the game polls its controllers).
  //   N64 (ports 1-4): a, b, start, z, l, r, up, down, left, right, cam_up,
  //                    cam_down, cam_left, cam_right (buttons); x, y (axes, -100..100)
  //   MD  (ports 1-2): up, down, left, right, a, b, c, x, y, z, mode, start
  //                    (x, y, z, mode require the default 6-button controller)
  //   NGPC (port 1):   up, down, left, right, a, b, option, power, debugger
  //   action: press (hold until release) | release | tap (auto-release after `frames`)
  // Returns "" on success, otherwise an error message.
  auto setControllerInput(u32 port, const string& control, const string& action,
                          double value, u32 frames) -> string;

private:
  auto coreLoop(uintptr_t) -> void;
  auto onAudio(ares::Node::Audio::Stream stream) -> void;
  auto appendLog(string channel, string message) -> void;
  auto appendISViewerLine(string message) -> void;
  auto flushISViewerLine() -> void;
  auto onVideo(const u32* data, u32 pitch, u32 width, u32 height) -> void;
  auto applyInputState(ares::Node::Input::Input in) -> void;  // core thread, per poll
  auto pollTapReleases() -> void;                             // core thread, per frame
  auto setError(string message) -> bool;

  struct InputState {
    bool pressed = false;
    s64 axisValue = 0;
    u64 releaseAtFrame = 0;   // taps: frame at which to auto-release (0 = none)
  };
  std::map<const void*, InputState> _inputState;
  std::mutex _inputMutex;

  Options options{};
  System _system = System::None;
  string _region{};
  string _lastError{};
  double _videoFrequency = 60.0;

  atomic<bool> _running{false};
  atomic<bool> _paused{false};
  atomic<bool> _gameExited{false};
  atomic<u64> _frameCount{0};

  nall::thread _coreThread{};

  // frame-boundary join
  mutex _frameMutex{};
  condition_variable _frameCond{};
  bool _inFrame = false;

  // video grabber (latest composited frame, ARGB8888 packed)
  mutex _videoMutex{};
  condition_variable _videoCond{};
  std::vector<u32> _videoPixels{};
  u32 _videoWidth = 0;
  u32 _videoHeight = 0;
  bool _videoReady = false;

  // generic audio stream mixer + capture (driven by Platform::audio)
  static constexpr double AudioSampleRate = 48000.0;
  mutable mutex _audioMutex{};
  condition_variable _audioCond{};
  std::vector<ares::Node::Audio::Stream> _streams{};
  bool _capturing = false;
  u64 _captureTarget = 0;
  u64 _captureCount = 0;
  std::vector<s16> _wavLeft{};
  std::vector<s16> _wavRight{};
  u32 _wavRate = 0;

  // log ring
  mutex _logMutex{};
  std::deque<LogLine> _logLines{};
  string _pendingISViewer{};  //partial ISViewer line awaiting '\n' (guarded by _logMutex)
};

}
