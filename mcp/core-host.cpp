#include <mcp/core-host.hpp>
#include <mcp/platform.hpp>

#include <nall/gdb/server.hpp>
#include <nall/location.hpp>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>

using namespace std::chrono;

namespace mcp {

// --- system helpers --------------------------------------------------------

auto CoreHost::systemId(System s) -> string {
  switch(s) {
    case System::N64: return "n64";
    case System::MegaDrive: return "md";
    case System::NeoGeoPocketColor: return "ngpc";
    default: return {};
  }
}

auto CoreHost::systemDisplayName(System s) -> string {
  switch(s) {
    case System::N64: return "Nintendo 64";
    case System::MegaDrive: return "Mega Drive";
    case System::NeoGeoPocketColor: return "Neo Geo Pocket Color";
    default: return {};
  }
}

auto CoreHost::parseSystem(const string& name) -> System {
  auto lower = string{name}.downcase();
  if(lower == "n64" || lower == "nintendo64" || lower == "nintendo 64") return System::N64;
  if(lower == "md" || lower == "megadrive" || lower == "mega drive" || lower == "genesis") return System::MegaDrive;
  if(lower == "ngpc" || lower == "ngp" || lower == "neogeopocketcolor" || lower == "neo geo pocket color") return System::NeoGeoPocketColor;
  return System::None;
}

auto CoreHost::detectSystem(const string& romPath) -> System {
  auto ext = Location::suffix(romPath).downcase();
  if(ext == ".z64" || ext == ".n64" || ext == ".v64") return System::N64;
  if(ext == ".md" || ext == ".gen" || ext == ".smd" || ext == ".bin") return System::MegaDrive;
  if(ext == ".ngpc" || ext == ".ngc") return System::NeoGeoPocketColor;
  return System::None;
}

auto CoreHost::setError(string message) -> bool {
  _lastError = message;
  std::fprintf(stderr, "ares-mcp: %s\n", message.data());
  std::fflush(stderr);
  return false;
}

// --- lifecycle -------------------------------------------------------------

auto CoreHost::load(const Options& opts) -> bool {
  options = opts;
  _lastError = {};

  //wire the platform callbacks (once; they point at this host)
  if(!platform.onPak) {
    platform.onAttach = [this](ares::Node::Object node) -> void {
      if(auto stream = node->cast<ares::Node::Audio::Stream>()) {
        stream->setResamplerFrequency(AudioSampleRate);
        lock_guard<mutex> lock(_audioMutex);
        if(std::find(_streams.begin(), _streams.end(), stream) == _streams.end()) {
          _streams.push_back(stream);
        }
      }
    };
    platform.onDetach = [this](ares::Node::Object node) -> void {
      if(auto stream = node->cast<ares::Node::Audio::Stream>()) {
        lock_guard<mutex> lock(_audioMutex);
        std::erase(_streams, stream);
      }
    };
    platform.onPak = [this](ares::Node::Object node) -> std::shared_ptr<vfs::directory> {
      if(!node) return nullptr;
      auto name = node->name();
      if(name == "Nintendo 64" || name == "Mega Drive" || name == "Neo Geo Pocket Color") {
        return systemPak ? systemPak->pak : nullptr;
      }
      if(name == "Nintendo 64 Cartridge" || name == "Mega Drive Cartridge" || name == "Neo Geo Pocket Color Cartridge") {
        return game ? game->pak : nullptr;
      }
      if(name == "Gamepad") return gamepad ? gamepad->pak : nullptr;
      return nullptr;
    };
    platform.onLog = [this](string channel, string message) -> void {
      //The ISViewer tracer (libdragon emulog/debugf) is a terminal tracer with
      //autoLineBreak off, so it notifies one character at a time. Reassemble
      //those into lines (split on '\n') so ares_log shows readable output.
      if(channel == "Cartridge ISViewer") {
        appendISViewerLine(message);
        return;
      }
      //Any other log activity means the ISViewer stream is done for now;
      //flush any partial line so it is not lost.
      flushISViewerLine();
      appendLog(channel, message);
    };
    platform.onStatus = [this](string message) -> void {
      appendLog("STATUS", message);
    };
    platform.onVideo = [this](const u32* data, u32 pitch, u32 width, u32 height) -> void {
      onVideo(data, pitch, width, height);
    };
    platform.onRefreshRate = [this](double rate) -> void {
      if(rate > 10.0 && rate < 240.0) {
        _videoFrequency = rate;
      }
    };
    platform.onAudio = [this](ares::Node::Audio::Stream stream) -> void {
      onAudio(stream);
    };
    platform.onEvent = [this](ares::Event event) -> void {
      if(event == ares::Event::Shutdown) {
        _gameExited = true;
        appendLog("STATUS", "game requested exit (XIOCTL)");
      }
    };
    platform.onInput = [this](ares::Node::Input::Input in) -> void {
      applyInputState(in);
    };
  }

  //clean up any previous session
  unload();

  //resolve target system
  System targetSystem = System::None;
  if(options.system && string{options.system}.downcase() != "auto") {
    targetSystem = parseSystem(options.system);
    if(targetSystem == System::None) {
      return setError(string{"unknown system '", options.system, "' (supported: n64, md, ngpc)"});
    }
  } else {
    targetSystem = detectSystem(options.rom);
    if(targetSystem == System::None) {
      return setError(string{"could not detect system from ROM extension '", options.rom,
        "' (supported: .z64/.n64/.v64 for n64, .md/.gen/.smd/.bin for md, .ngpc/.ngc for ngpc; or pass system explicitly)"});
    }
  }

  if(targetSystem == System::N64) {
    //1) game: parse the ROM header, build the in-memory game pak
    game = mia::Medium::create("Nintendo 64");
    if(auto result = game->load(options.rom); result != successful) {
      string msg = string{"failed to load ROM: ", options.rom};
      if(result.info) msg.append(" (").append(result.info).append(")");
      return setError(msg);
    }
    appendLog("STATUS", string{"ROM loaded [n64]: "
      , game->pak->attribute("title"), " ["
      , game->pak->attribute("region"), ", CIC "
      , game->pak->attribute("cic"), "]"});

    //2) system: PIF ROMs come from built-in resources; no external BIOS needed
    systemPak = mia::System::create("Nintendo 64");
    if(systemPak->load() != successful) {
      return setError("failed to load N64 system pak");
    }

    //3) region (from the ROM header, or forced)
    auto reqRegion = string{options.region}.downcase();
    if(reqRegion == "pal") _region = "PAL";
    else if(reqRegion == "ntsc" || reqRegion == "ntsc-u" || reqRegion == "ntsc-j") _region = "NTSC";
    else _region = game->pak->attribute("region");
    bool pal = (_region == "PAL");
    _videoFrequency = pal ? 50.0 : 60.0;

    //4) core options (see option() in ares/n64/system/system.cpp)
    ares::Nintendo64::option("Enable GPU acceleration", options.gpu);
    ares::Nintendo64::option("Homebrew Mode", options.homebrew);
    ares::Nintendo64::option("Deterministic Entropy", options.deterministic);
    ares::Nintendo64::option("Recompiler", options.recompiler);
    ares::Nintendo64::option("Expansion Pak", options.expansionPak);

    //5) core (the GDB server must be reset BEFORE the core loads: the core's
    //    System::initDebugHooks() wires the debugger hooks, which reset() clears)
    if(options.gdb) GDB::server.reset();
    auto name = string{"[Nintendo] Nintendo 64 (", pal ? "PAL" : "NTSC", ")"};
    if(!ares::Nintendo64::load(root, name)) {
      return setError("failed to load the N64 core");
    }

    //6) cartridge
    if(auto port = root->find<ares::Node::Port>("Cartridge Slot")) {
      port->allocate();
      port->connect();
    }

    //7) controller 1 (+ controller pak persisted in saveDir)
    if(auto port = root->find<ares::Node::Port>("Controller Port 1")) {
      auto peripheral = port->allocate("Gamepad");
      port->connect();
      if(auto pakPort = peripheral->find<ares::Node::Port>("Pak")) {
        bool needsCpak = game->pak->attribute({"port", 1, "/cpak"}).boolean() ||
                         game->pak->attribute("cic") == "6105";  //64MB carts use a controller pak
        if(needsCpak) {
          directory::create(options.saveDir);
          gamepad = mia::Pak::create("Nintendo 64");
          gamepad->pak->append("save.pak", 32_KiB);
          gamepad->load("save.pak", ".pak", options.saveDir);
          pakPort->allocate("Controller Pak");
          pakPort->connect();
        }
      }
    }

    //8) GDB remote debug server
    if(options.gdb) {
      GDB::server.close();
      if(!GDB::server.open(options.gdbPort, true)) {
        return setError(string{"failed to open the GDB server on port ", (string)options.gdbPort});
      }
    }
  } else if(targetSystem == System::MegaDrive) {
    game = mia::Medium::create("Mega Drive");
    if(auto result = game->load(options.rom); result != successful) {
      string msg = string{"failed to load ROM: ", options.rom};
      if(result.info) msg.append(" (").append(result.info).append(")");
      return setError(msg);
    }

    systemPak = mia::System::create("Mega Drive");
    if(systemPak->load() != successful) {
      return setError("failed to load Mega Drive system pak");
    }

    auto reqRegion = string{options.region}.downcase();
    if(reqRegion == "pal") _region = "PAL";
    else if(reqRegion == "ntsc-j") _region = "NTSC-J";
    else if(reqRegion == "ntsc" || reqRegion == "ntsc-u") _region = "NTSC-U";
    else {
      auto headerRegion = game->pak->attribute("region");
      if(headerRegion.find("NTSC-U")) _region = "NTSC-U";
      else if(headerRegion.find("NTSC-J")) _region = "NTSC-J";
      else if(headerRegion.find("PAL")) _region = "PAL";
      else _region = "NTSC-U";
    }
    _videoFrequency = (_region == "PAL") ? 50.0 : 60.0;

    ares::MegaDrive::option("TMSS", options.tmss ? "true" : "false");
    auto name = string{"[Sega] Mega Drive (", _region, ")"};
    if(!ares::MegaDrive::load(root, name)) {
      return setError("failed to load the Mega Drive core");
    }

    appendLog("STATUS", string{"ROM loaded [md]: ", game->pak->attribute("title"), " [", _region, "]"});

    if(auto port = root->find<ares::Node::Port>("Cartridge Slot")) {
      port->allocate();
      port->connect();
    }

    auto padType = (string{options.controllerType}.downcase() == "3-button") ? "Control Pad" : "Fighting Pad";
    if(auto port = root->find<ares::Node::Port>("Controller Port 1")) {
      port->allocate(padType);
      port->connect();
    }
    if(auto port = root->find<ares::Node::Port>("Controller Port 2")) {
      port->allocate(padType);
      port->connect();
    }
  } else if(targetSystem == System::NeoGeoPocketColor) {
    string biosPath = options.bios;
    if(!biosPath) {
      if(const char* env = std::getenv("ARES_NGPC_BIOS")) biosPath = env;
    }
    if(!biosPath || !file::exists(biosPath)) {
      return setError("Neo Geo Pocket Color requires a BIOS file: pass 'bios' (or set ARES_NGPC_BIOS)");
    }

    game = mia::Medium::create("Neo Geo Pocket Color");
    if(auto result = game->load(options.rom); result != successful) {
      string msg = string{"failed to load ROM: ", options.rom};
      if(result.info) msg.append(" (").append(result.info).append(")");
      return setError(msg);
    }

    systemPak = mia::System::create("Neo Geo Pocket Color");
    if(systemPak->load(biosPath) != successful) {
      return setError(string{"failed to load Neo Geo Pocket Color BIOS: ", biosPath});
    }

    _region = "World";
    _videoFrequency = 60.0;

    if(!ares::NeoGeoPocket::load(root, "[SNK] Neo Geo Pocket Color")) {
      return setError("failed to load the Neo Geo Pocket Color core");
    }

    appendLog("STATUS", string{"ROM loaded [ngpc]: ", game->pak->attribute("title"), " [World]"});

    if(auto port = root->find<ares::Node::Port>("Cartridge Slot")) {
      port->allocate();
      port->connect();
    }
    if(auto fastBoot = root->find<ares::Node::Setting::Boolean>("Fast Boot")) {
      fastBoot->setValue(options.fastBoot);
    }
  }

  _system = targetSystem;
  return true;
}

auto CoreHost::power() -> void {
  if(!root) return;
  _frameCount = 0;
  _gameExited = false;
  {
    lock_guard<mutex> lock(_inputMutex);
    _inputState.clear();  //fresh power-on: all inputs neutral
  }
  {
    lock_guard<mutex> lock(_videoMutex);
    _videoReady = false;
    _videoPixels.clear();
    _videoWidth = 0;
    _videoHeight = 0;
  }
  root->power();
}

auto CoreHost::unload() -> void {
  stop();

  if(root) {
    root->unload();  //the core saves its paks (in-memory) before unloading
    root = nullptr;
  }

  {
    lock_guard<mutex> lock(_audioMutex);
    _streams.clear();
    _capturing = false;
    _audioCond.notify_all();
  }

  //persist save files to saveDir
  if(game) game->save(options.saveDir);
  if(gamepad) gamepad->save("save.pak", ".pak", options.saveDir);

  if(_system == System::N64) {
    GDB::server.close();
  }
  game.reset();
  systemPak.reset();
  gamepad.reset();
  _system = System::None;
  _region = {};
  _frameCount = 0;
  _gameExited = false;
  {
    lock_guard<mutex> lock(_videoMutex);
    _videoReady = false;
    _videoPixels.clear();
    _videoWidth = 0;
    _videoHeight = 0;
  }
  {
    lock_guard<mutex> lock(_inputMutex);
    _inputState.clear();
  }
}

// --- frame loop --------------------------------------------------------------

auto CoreHost::start() -> void {
  if(_running) return;
  _running = true;
  _coreThread = nall::thread::create(std::bind_front(&CoreHost::coreLoop, this));
}

auto CoreHost::stop() -> void {
  if(!_running) return;
  _running = false;
  _coreThread.join();
  _frameCond.notify_all();
  {
    lock_guard<mutex> lock(_audioMutex);
    _audioCond.notify_all();
  }
  flushISViewerLine();  //capture any trailing text that had no final newline
}

auto CoreHost::pause() -> void {
  _paused = true;
}

auto CoreHost::resume() -> void {
  _paused = false;
}

auto CoreHost::sync() -> void {
  unique_lock<mutex> lock(_frameMutex);
  _frameCond.wait(lock, [&] { return !_inFrame || !_running; });
}

auto CoreHost::runFrames(u32 frames) -> void {
  auto target = _frameCount + frames;
  unique_lock<mutex> lock(_frameMutex);
  _frameCond.wait(lock, [&] {
    return _frameCount >= target || _gameExited || !_running;
  });
}

auto CoreHost::coreLoop(uintptr_t) -> void {
  nall::thread::setName("dev.ares.mcp.core");
  auto last = steady_clock::now();

  while(_running) {
    if(!root) {
      std::this_thread::sleep_for(milliseconds(10));
      continue;
    }

    const bool useGdb = (options.gdb && _system == System::N64);

    //a debugger (breakpoint / single-step / exception) halts execution;
    //service the GDB server until it resumes
    if(useGdb && GDB::server.isHalted()) {
      GDB::server.updateLoop();
      continue;
    }

    if(_paused || (useGdb && options.awaitDebugger && !GDB::server.hasClient())) {
      if(useGdb) GDB::server.updateLoop();
      std::this_thread::sleep_for(milliseconds(5));
      continue;
    }

    if(useGdb) GDB::server.updateLoop();

    {
      lock_guard<mutex> lock(_frameMutex);
      _inFrame = true;
    }
    root->run();  //one frame of simulation
    _frameCount++;
    pollTapReleases();
    {
      lock_guard<mutex> lock(_frameMutex);
      _inFrame = false;
      _frameCond.notify_all();
    }

    if(useGdb) GDB::server.updateLoop();

    //pace to real time; if the CPU cannot keep up, fall behind rather than spinning
    auto period = nanoseconds((u64)(1'000'000'000.0 / _videoFrequency));
    auto now = steady_clock::now();
    if(auto elapsed = now - last; elapsed < period) {
      std::this_thread::sleep_for(period - elapsed);
    }
    last = steady_clock::now();
  }
}

// --- generic audio mixer ---------------------------------------------------

auto CoreHost::onAudio(ares::Node::Audio::Stream) -> void {
  lock_guard<mutex> lock(_audioMutex);
  if(_streams.empty()) return;

  while(true) {
    for(auto& stream : _streams) {
      if(!stream->pending()) return;
    }

    f64 samples[2] = {0.0, 0.0};
    for(auto& stream : _streams) {
      f64 buffer[2] = {0.0, 0.0};
      u32 channels = stream->read(buffer);
      if(channels == 1) {
        samples[0] += buffer[0];
        samples[1] += buffer[0];
      } else if(channels >= 2) {
        samples[0] += buffer[0];
        samples[1] += buffer[1];
      }
    }

    if(_capturing) {
      auto toS16 = [](f64 value) -> s16 {
        if(value > 1.0) value = 1.0;
        if(value < -1.0) value = -1.0;
        return (s16)(value * 32767.0);
      };
      _wavLeft.push_back(toS16(samples[0]));
      _wavRight.push_back(toS16(samples[1]));
      _captureCount++;
      if(_captureCount >= _captureTarget) {
        _capturing = false;
        _audioCond.notify_all();
      }
    }
  }
}

auto CoreHost::audioRate() const -> u32 {
  lock_guard<mutex> lock(_audioMutex);
  return root && !_streams.empty() ? (u32)AudioSampleRate : 0;
}

auto CoreHost::startWavCapture(u32 seconds) -> bool {
  lock_guard<mutex> lock(_audioMutex);
  if(!root || _streams.empty() || _capturing) return false;
  _wavRate = (u32)AudioSampleRate;
  _captureTarget = (u64)seconds * _wavRate;
  _captureCount = 0;
  _wavLeft.clear();
  _wavRight.clear();
  _capturing = true;
  return true;
}

auto CoreHost::finishWavCapture(string path) -> bool {
  std::vector<s16> left;
  std::vector<s16> right;
  u32 rate = 0;
  {
    unique_lock<mutex> lock(_audioMutex);
    //bound the wait: a game that produces no audio never fills the capture,
    //and we must not hold the caller (e.g. the MCP server) hostage forever
    u64 seconds = _wavRate ? _captureTarget / _wavRate : 30;
    if(seconds < 1) seconds = 1;
    _audioCond.wait_for(lock, (seconds * 2 + 30) * 1s, [&] { return !_capturing || !_running; });
    left = std::move(_wavLeft);
    right = std::move(_wavRight);
    rate = _wavRate;
    _wavLeft.clear();
    _wavRight.clear();
  }
  if(left.empty()) return false;
  return Encode::WAV::stereo<s16>(
    path,
    std::span<const s16>{left.data(), left.size()},
    std::span<const s16>{right.data(), right.size()},
    rate
  );
}

// --- media ---------------------------------------------------------------------

auto CoreHost::onVideo(const u32* data, u32 pitch, u32 width, u32 height) -> void {
  if(!data || width == 0 || height == 0) return;
  const u32 stride = pitch >> 2;
  {
    lock_guard<mutex> lock(_videoMutex);
    _videoPixels.resize((size_t)width * height);
    for(u32 y = 0; y < height; y++) {
      std::memcpy(_videoPixels.data() + (size_t)y * width, data + (size_t)y * stride, width * sizeof(u32));
    }
    _videoWidth = width;
    _videoHeight = height;
    _videoReady = true;
  }
  _videoCond.notify_all();
}

auto CoreHost::screenshot(string path) -> bool {
  //The Screen node composites asynchronously on its own thread (it outlives
  //stop(), which only joins the core loop); wait for the first frame.
  {
    unique_lock<mutex> lock(_videoMutex);
    _videoCond.wait_for(lock, std::chrono::seconds(30), [&] { return _videoReady; });
  }
  std::vector<u32> pixels;
  u32 width = 0, height = 0;
  {
    lock_guard<mutex> lock(_videoMutex);
    if(!_videoReady) return false;
    pixels = _videoPixels;
    width = _videoWidth;
    height = _videoHeight;
  }
  return Encode::PNG::RGB8(path, pixels.data(), width * sizeof(u32), width, height);
}

// --- controller input --------------------------------------------------------

auto CoreHost::setControllerInput(u32 port, const string& control, const string& action,
                                  double value, u32 frames) -> string {
  if(!root) return "no ROM loaded";
  if(action != "press" && action != "release" && action != "tap")
    return "action must be 'press', 'release', or 'tap'";

  ares::Node::Input::Input node;
  bool isAxis = false;

  if(_system == System::N64) {
    if(port < 1 || port > 4) return "port must be 1-4 for N64";
    static const ares::Nintendo64::ControllerPort* ports[] = {
      nullptr,
      &ares::Nintendo64::controllerPort1,
      &ares::Nintendo64::controllerPort2,
      &ares::Nintendo64::controllerPort3,
      &ares::Nintendo64::controllerPort4,
    };
    auto* gamepad = dynamic_cast<ares::Nintendo64::Gamepad*>(ports[port]->device.get());
    if(!gamepad) return string{"no gamepad attached to port ", port};

    if(control == "a") node = gamepad->a;
    else if(control == "b") node = gamepad->b;
    else if(control == "start") node = gamepad->start;
    else if(control == "z") node = gamepad->z;
    else if(control == "l") node = gamepad->l;
    else if(control == "r") node = gamepad->r;
    else if(control == "up") node = gamepad->up;
    else if(control == "down") node = gamepad->down;
    else if(control == "left") node = gamepad->left;
    else if(control == "right") node = gamepad->right;
    else if(control == "cam_up") node = gamepad->cameraUp;
    else if(control == "cam_down") node = gamepad->cameraDown;
    else if(control == "cam_left") node = gamepad->cameraLeft;
    else if(control == "cam_right") node = gamepad->cameraRight;
    else if(control == "x") node = gamepad->x;
    else if(control == "y") node = gamepad->y;
    else return string{"unknown control '", control,
      "' for N64 (use a, b, start, z, l, r, up, down, left, right, cam_up, cam_down, "
      "cam_left, cam_right, x, y)"};
    if(!node) return string{"no gamepad attached to port ", port};
    isAxis = (control == "x" || control == "y");
  } else if(_system == System::MegaDrive) {
    if(port < 1 || port > 2) return "port must be 1-2 for Mega Drive";
    auto portNode = root->find<ares::Node::Port>(string{"Controller Port ", port});
    if(!portNode) return string{"controller port ", port, " not found"};

    string nodeName;
    if(control == "up") nodeName = "Up";
    else if(control == "down") nodeName = "Down";
    else if(control == "left") nodeName = "Left";
    else if(control == "right") nodeName = "Right";
    else if(control == "a") nodeName = "A";
    else if(control == "b") nodeName = "B";
    else if(control == "c") nodeName = "C";
    else if(control == "x") nodeName = "X";
    else if(control == "y") nodeName = "Y";
    else if(control == "z") nodeName = "Z";
    else if(control == "mode") nodeName = "Mode";
    else if(control == "start") nodeName = "Start";
    else return string{"unknown control '", control,
      "' for Mega Drive (use up, down, left, right, a, b, c, x, y, z, mode, start)"};

    node = portNode->scan<ares::Node::Input::Button>(nodeName);
    if(!node) {
      return string{"control '", control, "' is not available on the attached Mega Drive controller (port ",
        port, "; use controller_type='6-button' for x/y/z/mode)"};
    }
  } else if(_system == System::NeoGeoPocketColor) {
    if(port != 1) return "port must be 1 for Neo Geo Pocket Color (handheld)";
    auto controlsNode = root->find<ares::Node::Object>("Controls");
    if(!controlsNode) return "Controls node not found";

    string nodeName;
    if(control == "up") nodeName = "Up";
    else if(control == "down") nodeName = "Down";
    else if(control == "left") nodeName = "Left";
    else if(control == "right") nodeName = "Right";
    else if(control == "a") nodeName = "A";
    else if(control == "b") nodeName = "B";
    else if(control == "option") nodeName = "Option";
    else if(control == "power") nodeName = "Power";
    else if(control == "debugger") nodeName = "Debugger";
    else return string{"unknown control '", control,
      "' for Neo Geo Pocket Color (use up, down, left, right, a, b, option, power, debugger)"};

    node = controlsNode->find<ares::Node::Input::Button>(nodeName);
    if(!node) return string{"control '", control, "' not found on Neo Geo Pocket Color"};
  } else {
    return "no supported system loaded";
  }

  if(isAxis) {
    if(action == "release") value = 0.0;  //release centers the stick
    if(value > 100.0) value = 100.0;
    if(value < -100.0) value = -100.0;
  }

  {
    lock_guard<mutex> lock(_inputMutex);
    auto& s = _inputState[static_cast<const void*>(node.get())];
    if(isAxis) {
      s.axisValue = (s64)(value * 32767.0 / 100.0);
      s.releaseAtFrame = 0;
    } else if(action == "release") {
      s.pressed = false;
      s.releaseAtFrame = 0;
    } else {  //press or tap
      s.pressed = true;
      s.releaseAtFrame = (action == "tap") ? (_frameCount + frames) : 0;
    }
  }
  return {};
}

//called from the core thread every time the game polls its controllers
// (the platform callback contract: set the current value of each node)
auto CoreHost::applyInputState(ares::Node::Input::Input in) -> void {
  if(auto button = std::dynamic_pointer_cast<ares::Core::Input::Button>(in)) {
    bool value = false;
    {
      lock_guard<mutex> lock(_inputMutex);
      if(auto it = _inputState.find(static_cast<const void*>(in.get())); it != _inputState.end())
        value = it->second.pressed;
    }
    button->setValue(value);
  } else if(auto axis = std::dynamic_pointer_cast<ares::Core::Input::Axis>(in)) {
    s64 value = 0;
    {
      lock_guard<mutex> lock(_inputMutex);
      if(auto it = _inputState.find(static_cast<const void*>(in.get())); it != _inputState.end())
        value = it->second.axisValue;
    }
    axis->setValue(value);
  }
}

//core thread, once per frame: auto-release taps that are done
auto CoreHost::pollTapReleases() -> void {
  lock_guard<mutex> lock(_inputMutex);
  for(auto& [node, state] : _inputState) {
    if(state.releaseAtFrame && _frameCount >= state.releaseAtFrame) {
      state.pressed = false;
      state.releaseAtFrame = 0;
    }
  }
}

// --- log -------------------------------------------------------------------------

auto CoreHost::appendLog(string channel, string message) -> void {
  if(verboseLog) {
    std::fprintf(stderr, "[%s] %s\n", channel.data(), message.data());
    std::fflush(stderr);
  }
  lock_guard<mutex> lock(_logMutex);
  _logLines.push_back(LogLine{channel, message});
  if(_logLines.size() > 4000) _logLines.pop_front();
}

auto CoreHost::appendISViewerLine(string message) -> void {
  lock_guard<mutex> lock(_logMutex);
  _pendingISViewer.append(message);
  while(true) {
    auto pos = _pendingISViewer.find("\n");
    if(!pos) break;
    auto line = _pendingISViewer.slice(0, pos.get());
    _pendingISViewer.remove(0, pos.get() + 1);
    _logLines.push_back(LogLine{"Cartridge ISViewer", line});
    if(_logLines.size() > 4000) _logLines.pop_front();
  }
}

auto CoreHost::flushISViewerLine() -> void {
  lock_guard<mutex> lock(_logMutex);
  if(_pendingISViewer.size() == 0) return;
  _logLines.push_back(LogLine{"Cartridge ISViewer", _pendingISViewer});
  _pendingISViewer.reset();
  if(_logLines.size() > 4000) _logLines.pop_front();
}

auto CoreHost::logRead(u32 limit, string filter) -> std::vector<LogLine> {
  std::vector<LogLine> result;
  lock_guard<mutex> lock(_logMutex);
  for(auto it = _logLines.rbegin(); it != _logLines.rend() && result.size() < limit; ++it) {
    if(filter && !it->channel.find(filter) && !it->message.find(filter)) continue;
    result.push_back(*it);
  }
  std::reverse(result.begin(), result.end());
  return result;
}

// --- save states --------------------------------------------------------------------

auto CoreHost::saveState(string path) -> bool {
  if(!root) return false;
  sync();
  auto state = root->serialize(true);
  if(!state) return false;
  return file::write(path, std::span<const u8>{state.data(), state.size()});
}

auto CoreHost::loadState(string path) -> bool {
  if(!root) return false;
  auto data = file::read(path);
  if(data.empty()) return false;
  sync();
  serializer state(data.data(), (u32)data.size());
  return root->unserialize(state);
}

// --- info -----------------------------------------------------------------------------

auto CoreHost::gameName() const -> string {
  return root ? root->game() : string{};
}

auto CoreHost::gdbStatus() const -> string {
  if(!options.gdb) return "GDB server disabled";
  if(_system != System::N64 && _system != System::None) return "GDB server not supported on this system";
  return GDB::server.getStatusText(options.gdbPort, true);
}

}
