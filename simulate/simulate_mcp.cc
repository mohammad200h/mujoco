// Copyright 2026 DeepMind Technologies Limited
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// The simulate app, plus a Model Context Protocol (MCP) server on stdin/stdout.
//
// Threads:
//   main    - simulate's render loop (unchanged)
//   physics - simulate's PhysicsThread (unchanged)
//   mcp     - reads JSON-RPC requests, one per line, and writes the responses
//   watcher - reloads the model when an .xml file in its folder changes, if "Auto reload" is on
//
// The window opens at the first tool call. Until then only the mcp thread is active, so clients can
// connect and list the tools without a window appearing.
//
// The mcp and watcher threads never touch the simulation. They queue tasks which McpAdapter runs in
// PollEvents(), i.e. where simulate handles mouse and keyboard events: on the render thread, with
// Simulate::mtx held.

// Reuse everything in main.cc (model loading, physics loop, plugin scanning) except main() itself.
#define main simulate_main
#include "main.cc"
#undef main

#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <filesystem>
#include <functional>
#include <future>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#if defined(_WIN32)
  #include <fcntl.h>
  #include <io.h>
#endif

#include <nlohmann/json.hpp>
#include "lodepng.h"

namespace {

using json = nlohmann::json;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr auto kTaskTimeout = seconds(30);   // for the window to respond
constexpr auto kLoadTimeout = seconds(120);  // for a model to load
constexpr auto kStepTimeout = seconds(60);   // for one call of the step tool
constexpr auto kStepBudget  = milliseconds(10);  // stepping time per rendered frame
constexpr int  kMaxImageSize = 2048;  // width and height of off-screen screenshots
constexpr auto kWatchPeriod = milliseconds(250);  // between checks for changed model files

//---------------------------------------- render thread -------------------------------------------

// tasks submitted by other threads, run on the render thread
class TaskQueue {
 public:
  // run fn on the render thread and return its result, rethrows exceptions
  json Run(std::function<json()> fn) {
    auto task   = std::make_shared<Task>();
    task->fn    = std::packaged_task<json()>(std::move(fn));
    auto result = task->fn.get_future();
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (closed_) { throw std::runtime_error("the simulate window is closed"); }
      tasks_.push_back(task);
    }
    // on timeout, give up unless the task already started: it may refer to the caller's stack
    if (result.wait_for(kTaskTimeout) != std::future_status::ready && !task->claimed.exchange(true)) {
      throw std::runtime_error("the simulate window is not responding");
    }
    return result.get();
  }

  // run pending tasks, called on the render thread
  void Drain() {
    std::deque<std::shared_ptr<Task>> tasks;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      tasks.swap(tasks_);
    }
    for (auto& task : tasks) {
      if (!task->claimed.exchange(true)) { task->fn(); }
    }
  }

  // reject new tasks, fail pending ones
  void Close() {
    std::lock_guard<std::mutex> lock(mutex_);
    closed_ = true;
    for (auto& task : tasks_) {
      if (!task->claimed.exchange(true)) {
        task->fn = {};  // breaks the promise, waking the caller
      }
    }
    tasks_.clear();
  }

 private:
  struct Task {
    std::packaged_task<json()> fn;
    std::atomic_bool           claimed = false;
  };

  std::mutex                        mutex_;
  std::deque<std::shared_ptr<Task>> tasks_;
  bool                              closed_ = false;
};

struct Image {
  int                        width  = 0;
  int                        height = 0;
  std::vector<unsigned char> rgb;  // top row first
};

// GLFW window that also runs MCP tasks, captures frames and has an "Auto reload" option
class McpAdapter : public mj::GlfwAdapter {
 public:
  explicit McpAdapter(TaskQueue& queue) : queue_(queue) {}

  void PollEvents() override {
    if (!option_added_) { AddOption(); }
    mj::GlfwAdapter::PollEvents();
    queue_.Drain();
  }

  // state of the "Auto reload" checkbox, called on the render thread
  bool AutoReload() const { return auto_reload_ != 0; }

  void SwapBuffers() override {
    if (capture_) {
      capture_->set_value(ReadImage(state_.rect[include_ui_ ? 0 : 3]));
      capture_.reset();
    }
    mj::GlfwAdapter::SwapBuffers();
  }

  // capture the next rendered frame, called on the render thread
  void RequestCapture(std::shared_ptr<std::promise<Image>> capture, bool include_ui) {
    capture_    = std::move(capture);
    include_ui_ = include_ui;
  }

  // render a scene without showing it in the window, called on the render thread
  Image RenderOffscreen(mjvScene& scene, int width, int height) {
    const mjrRect rect = {0, 0, width, height};
    mjr_resizeOffscreen(width, height, &con_);
    mjr_setBuffer(mjFB_OFFSCREEN, &con_);
    mjr_render(rect, &scene, &con_);
    Image image = ReadImage(rect);
    mjr_setBuffer(mjFB_WINDOW, &con_);
    return image;
  }

 private:
  // append the "Auto reload" checkbox to the Option section, once simulate has created it
  void AddOption() {
    mjUI&         ui    = static_cast<mj::Simulate*>(state_.userdata)->ui0;
    const mjuiDef def[] = {{mjITEM_CHECKINT, "Auto reload", 1, &auto_reload_, ""}, {mjITEM_END}};
    for (int i = 0; i < ui.nsect; ++i) {
      if (std::string(ui.sect[i].name) == "Option") {
        mjui_addToSection(&ui, i, def);
        mjui_resize(&ui, &con_);
        mjr_addAux(ui.auxid, ui.width, ui.maxheight, ui.spacing.samples, &con_);
        mjui_update(-1, -1, &ui, &state_, &con_);
        break;
      }
    }
    option_added_ = true;
  }

  // read pixels from the current framebuffer
  Image ReadImage(const mjrRect& rect) {
    Image image;
    image.width  = std::max(rect.width, 0);
    image.height = std::max(rect.height, 0);
    image.rgb.resize(static_cast<size_t>(3) * image.width * image.height);
    if (!image.rgb.empty()) {
      mjr_readPixels(image.rgb.data(), nullptr, rect, &con_);
      const size_t stride = static_cast<size_t>(3) * image.width;
      for (int r = 0; r < image.height / 2; ++r) {  // OpenGL has the bottom row first
        auto top = image.rgb.begin() + r * stride;
        std::swap_ranges(top, top + stride, image.rgb.begin() + (image.height - 1 - r) * stride);
      }
    }
    return image;
  }

  TaskQueue&                           queue_;
  std::shared_ptr<std::promise<Image>> capture_;
  bool                                 include_ui_   = false;
  bool                                 option_added_ = false;
  int                                  auto_reload_  = 1;
};

//------------------------------------------- auto reload ------------------------------------------

// last write time and size of each .xml file in a folder
using Snapshot =
    std::map<std::filesystem::path, std::pair<std::filesystem::file_time_type, std::uintmax_t>>;

Snapshot ScanXmlFiles(const std::filesystem::path& folder) {
  Snapshot                            result;
  std::error_code                     error;
  std::filesystem::directory_iterator it(folder, error), end;
  for (; !error && it != end; it.increment(error)) {
    if (it->path().extension() != ".xml") { continue; }
    std::error_code ignored;  // a file may disappear while scanning
    const auto      time = std::filesystem::last_write_time(it->path(), ignored);
    const auto      size = std::filesystem::file_size(it->path(), ignored);
    if (!ignored) { result[it->path()] = {time, size}; }
  }
  return result;
}

// while "Auto reload" is on, reload the model when an .xml file in its folder changes
void WatchModelFolder(TaskQueue& queue, mj::Simulate& sim, const McpAdapter& adapter) {
  struct State {
    bool           enabled = false;
    bool           loading = false;
    std::string    file;
    const mjModel* model = nullptr;
  };
  State                   last;
  std::optional<Snapshot> loaded;    // files as of the last load
  Snapshot                previous;  // files as of the last check

  while (!sim.exitrequest.load()) {
    std::this_thread::sleep_for(kWatchPeriod);
    try {
      State now;
      queue.Run([&]() -> json {
        now.enabled = adapter.AutoReload();
        now.loading = sim.droploadrequest.load() || sim.uiloadrequest.load() || sim.loadrequest;
        now.file    = sim.filename;
        now.model   = sim.m_;
        return nullptr;
      });
      if (!now.enabled || now.file.empty()) {
        loaded.reset();
        continue;
      }

      std::filesystem::path folder = std::filesystem::path(now.file).parent_path();
      if (folder.empty()) { folder = "."; }
      Snapshot files = ScanXmlFiles(folder);

      // Something else, e.g. load_model or the Reload button, started or finished a load since the
      // last check. Do not reload again for changes that it already picked up.
      const bool other_load = !last.loading && (now.loading || now.model != last.model);

      if (!loaded || now.file != last.file || other_load) {
        loaded = files;
      } else if (!now.loading && files != *loaded && files == previous) {
        // changed, and not still being written: same as pressing the Reload button
        queue.Run([&]() -> json {
          sim.uiloadrequest.fetch_add(1);
          return nullptr;
        });
        loaded      = files;
        now.loading = true;
      }
      previous = std::move(files);
      last     = std::move(now);
    } catch (const std::exception&) {
      // the window is closed or not responding, exitrequest tells which
    }
  }
}

//------------------------------------------- helpers ----------------------------------------------

// round to 6 significant digits, to keep responses short
json Num(mjtNum x) {
  char text[32];
  std::snprintf(text, sizeof(text), "%.6g", static_cast<double>(x));
  return std::strtod(text, nullptr);
}

json Vec(const mjtNum* x, int n) {
  json result = json::array();
  for (int i = 0; i < n; ++i) { result.push_back(Num(x[i])); }
  return result;
}

// scalar if n == 1, otherwise an array
json NumOrVec(const mjtNum* x, int n) {
  return n == 1 ? Num(x[0]) : Vec(x, n);
}

int QposDim(int type) {
  return type == mjJNT_FREE ? 7 : type == mjJNT_BALL ? 4 : 1;
}

int DofDim(int type) {
  return type == mjJNT_FREE ? 6 : type == mjJNT_BALL ? 3 : 1;
}

const char* JointType(int type) {
  switch (type) {
    case mjJNT_FREE:  return "free";
    case mjJNT_BALL:  return "ball";
    case mjJNT_SLIDE: return "slide";
    default:          return "hinge";
  }
}

// name of an element, or "#index" if it is unnamed
std::string Label(const std::string& name, int i) {
  return name.empty() ? "#" + std::to_string(i) : name;
}

std::vector<std::string> Labels(const std::vector<std::string>& names) {
  std::vector<std::string> result;
  for (const std::string& name : names) { result.push_back(Label(name, result.size())); }
  return result;
}

std::vector<std::string> Labels(const mjModel* model, mjtObj type, int n) {
  std::vector<std::string> result;
  for (int i = 0; i < n; ++i) {
    const char* name = mj_id2name(model, type, i);
    result.push_back(Label(name ? name : "", i));
  }
  return result;
}

// index of a name or "#index" label, throws if not found
int Find(const std::vector<std::string>& labels, const std::string& label, const char* kind) {
  auto it = std::find(labels.begin(), labels.end(), label);
  if (it != labels.end()) { return it - labels.begin(); }
  for (size_t i = 0; i < labels.size(); ++i) {
    if (label == "#" + std::to_string(i)) { return i; }
  }

  std::string message = "unknown " + std::string(kind) + " '" + label + "', ";
  if (labels.empty()) { throw std::invalid_argument(message + "the model has none"); }
  message += "available: ";
  for (size_t i = 0; i < labels.size() && i < 50; ++i) { message += (i ? ", " : "") + labels[i]; }
  if (labels.size() > 50) { message += ", ..."; }
  throw std::invalid_argument(message);
}

struct View {
  const char* name;
  mjtNum      azimuth;
  mjtNum      elevation;
};

// named views, for a model with x forward, y left and z up
constexpr View kViews[] = {
    {"front", 180, 0},
    {"back", 0, 0},
    {"left", -90, 0},
    {"right", 90, 0},
    {"top", 90, -90},
    {"bottom", 90, 90},
    {"isometric", 135, -30},
};

std::vector<std::string> ViewNames() {
  std::vector<std::string> result;
  for (const View& view : kViews) { result.push_back(view.name); }
  return result;
}

// read n numbers from a number (if n == 1) or an array
std::vector<mjtNum> ReadNums(const json& value, int n, const std::string& what) {
  std::vector<mjtNum> result;
  if (n == 1 && value.is_number()) {
    result.push_back(value.get<mjtNum>());
  } else if (value.is_array() && value.size() == static_cast<size_t>(n)) {
    for (const json& x : value) {
      if (x.is_number()) { result.push_back(x.get<mjtNum>()); }
    }
  }
  if (result.size() != static_cast<size_t>(n)) {
    throw std::invalid_argument(what + " needs " + std::to_string(n) + " number(s)");
  }
  return result;
}

json TextContent(const json& value) {
  std::string text = value.is_string()
                         ? value.get<std::string>()
                         : value.dump(-1, ' ', false, json::error_handler_t::replace);
  return json::array({{{"type", "text"}, {"text", std::move(text)}}});
}

std::string Base64(const std::vector<unsigned char>& in) {
  static constexpr char kChars[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve((in.size() + 2) / 3 * 4);
  for (size_t i = 0; i < in.size(); i += 3) {
    const size_t   left = in.size() - i;
    const unsigned bits =
        in[i] << 16 | (left > 1 ? in[i + 1] << 8 : 0) | (left > 2 ? in[i + 2] : 0);
    out += kChars[bits >> 18 & 63];
    out += kChars[bits >> 12 & 63];
    out += left > 1 ? kChars[bits >> 6 & 63] : '=';
    out += left > 2 ? kChars[bits & 63] : '=';
  }
  return out;
}

// shrink by the smallest integer factor that makes the image fit in max_width
Image Shrink(const Image& in, int max_width) {
  const int k = (in.width + max_width - 1) / max_width;
  if (k <= 1) { return in; }
  Image out;
  out.width  = in.width / k;
  out.height = std::max(in.height / k, 1);
  out.rgb.resize(static_cast<size_t>(3) * out.width * out.height);
  for (int r = 0; r < out.height; ++r) {
    for (int c = 0; c < out.width; ++c) {
      for (int channel = 0; channel < 3; ++channel) {
        int sum = 0, count = 0;
        for (int y = r * k; y < std::min((r + 1) * k, in.height); ++y) {
          for (int x = c * k; x < (c + 1) * k; ++x, ++count) {
            sum += in.rgb[3 * (static_cast<size_t>(y) * in.width + x) + channel];
          }
        }
        out.rgb[3 * (static_cast<size_t>(r) * out.width + c) + channel] = sum / count;
      }
    }
  }
  return out;
}

//-------------------------------------------- server ----------------------------------------------

class McpServer {
 public:
  McpServer(TaskQueue& queue, std::FILE* out) : queue_(queue), out_(out) { AddTools(); }

  // block until a tool is called, returns false if the client disconnected without calling any
  bool WaitForFirstCall() { return window_needed_.get_future().get(); }

  // provide the window, called once on the main thread after WaitForFirstCall
  void Attach(mj::Simulate& sim, McpAdapter& adapter) {
    sim_     = &sim;
    adapter_ = &adapter;
    window_attached_.set_value();
  }

  // serve requests until stdin is closed, then close the window
  void Serve() {
    std::string line;
    while (std::getline(std::cin, line)) {
      if (line.find_first_not_of(" \t\r") == std::string::npos) { continue; }
      json response = Handle(line);
      if (response.is_null()) { continue; }
      std::string text = response.dump(-1, ' ', false, json::error_handler_t::replace) + "\n";
      std::fwrite(text.data(), 1, text.size(), out_);
      std::fflush(out_);
    }
    if (!window_requested_) {
      window_needed_.set_value(false);
      return;
    }
    try {
      WaitUntilLoaded();  // simulate cannot exit cleanly in the middle of loading
    } catch (const std::exception&) {}
    sim_->exitrequest.store(1);
  }

 private:
  struct Tool {
    std::string                      name;
    std::string                      description;
    json                             properties;
    json                             required;
    std::function<json(const json&)> call;  // arguments -> MCP content array
  };

  //------------------------------------------ protocol --------------------------------------------

  static json Error(const json& id, int code, const std::string& message) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
  }

  // returns null if there is nothing to respond
  json Handle(const std::string& line) {
    json request = json::parse(line, nullptr, /* allow_exceptions = */ false);
    if (request.is_discarded()) { return Error(nullptr, -32700, "parse error"); }
    if (!request.is_object()) { return Error(nullptr, -32600, "invalid request"); }

    const bool has_id = request.contains("id");
    const json id     = has_id ? request["id"] : json();
    if (!request.contains("method") || !request["method"].is_string()) {
      return has_id ? Error(id, -32600, "invalid request") : json();
    }
    if (!has_id) { return nullptr; }  // notification

    const std::string method = request["method"];
    const json        params = request.value("params", json::object());
    if (!params.is_object()) { return Error(id, -32602, "params must be an object"); }

    json result;
    if (method == "initialize") {
      result = Initialize(params);
    } else if (method == "ping") {
      result = json::object();
    } else if (method == "tools/list") {
      result = ListTools();
    } else if (method == "tools/call") {
      const json name = params.value("name", json());
      auto       tool = std::find_if(
          tools_.begin(), tools_.end(), [&](const Tool& t) { return name == json(t.name); });
      if (tool == tools_.end()) { return Error(id, -32602, "unknown tool: " + name.dump()); }
      result = CallTool(*tool, params.value("arguments", json::object()));
    } else {
      return Error(id, -32601, "method not found: " + method);
    }
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
  }

  static json Initialize(const json& params) {
    static const std::vector<json> kVersions = {
        "2025-11-25", "2025-06-18", "2025-03-26", "2024-11-05"};
    json version = params.value("protocolVersion", json());
    if (std::find(kVersions.begin(), kVersions.end(), version) == kVersions.end()) {
      version = kVersions.front();
    }
    return {
        {"protocolVersion", version},
        {"capabilities", {{"tools", json::object()}}},
        {"serverInfo", {{"name", "mujoco-simulate"}, {"version", mj_versionString()}}},
        {"instructions",
         "Controls a live MuJoCo simulate window which the user can also see and use. "
         "The window opens at the first tool call, so only call tools when MuJoCo is needed. Call "
         "get_model_info first to learn the names of joints and controls. Unnamed elements are "
         "called '#index'. For repeatable experiments, pause and then use step. Angles are in "
         "radians, except for the camera (degrees)."}};
  }

  json ListTools() const {
    json tools = json::array();
    for (const Tool& tool : tools_) {
      tools.push_back({{"name", tool.name},
                       {"description", tool.description},
                       {"inputSchema",
                        {{"type", "object"},
                         {"properties", tool.properties},
                         {"required", tool.required},
                         {"additionalProperties", false}}}});
    }
    return {{"tools", tools}};
  }

  json CallTool(const Tool& tool, const json& args) {
    try {
      if (!args.is_object()) { throw std::invalid_argument("arguments must be an object"); }
      for (const auto& [key, value] : args.items()) {
        if (!tool.properties.contains(key)) {
          throw std::invalid_argument("unknown argument '" + key + "'");
        }
      }
      for (const json& key : tool.required) {
        if (!args.contains(key.get<std::string>())) {
          throw std::invalid_argument("missing argument '" + key.get<std::string>() + "'");
        }
      }
      EnsureWindow();
      WaitUntilLoaded();
      return {{"content", tool.call(args)}, {"isError", false}};
    } catch (const std::exception& e) {
      return {{"content", TextContent(std::string("Error: ") + e.what())}, {"isError", true}};
    }
  }

  //------------------------------------- access to the simulation ---------------------------------

  // have the main thread open the window if it has not been opened yet
  void EnsureWindow() {
    if (window_requested_) { return; }
    window_requested_ = true;
    window_needed_.set_value(true);
    window_attached_.get_future().wait();
  }

  // wait until no model is being loaded
  void WaitUntilLoaded() {
    const auto deadline = std::chrono::steady_clock::now() + kLoadTimeout;
    while (queue_.Run([this]() -> json {
      return sim_->droploadrequest.load() || sim_->uiloadrequest.load() || sim_->loadrequest;
    })) {
      if (std::chrono::steady_clock::now() > deadline) {
        throw std::runtime_error("a model is still loading");
      }
      std::this_thread::sleep_for(milliseconds(10));
    }
  }

  // run fn(model, data) on the render thread
  template <typename F>
  json WithModel(F fn) {
    return queue_.Run([this, &fn]() -> json {
      if (!sim_->m_ || !sim_->d_) {
        throw std::runtime_error("no model is loaded, use load_model first");
      }
      return fn(sim_->m_, sim_->d_);
    });
  }

  // summary returned by all tools that change the simulation
  json Summary(const mjModel* model, const mjData* data) const {
    json result = {{"time", Num(data->time)}, {"running", sim_->run != 0}};
    for (int i = 0; i < mjNWARNING; ++i) {
      if (data->warning[i].number) {
        result["warnings"].push_back(mju_warningText(i, data->warning[i].lastinfo));
      }
    }
    return result;
  }

  void SetRun(bool run) {
    sim_->run           = run;
    sim_->pert.active   = 0;
    sim_->load_error[0] = '\0';
    if (run) { sim_->scrub_index = 0; }
    sim_->pending_.ui_update_simulation = true;
  }

  //-------------------------------------------- tools ---------------------------------------------

  void AddTools() {
    const json none = json::object();

    tools_.push_back(
        {"load_model",
         "Load a MuJoCo model (.xml, .mjb or another supported format) into the window, replacing "
         "the current one.",
         {{"path", {{"type", "string"}, {"description", "Path of the model file."}}}},
         {"path"},
         [this](const json& args) { return LoadModelFile(args); }});

    tools_.push_back({"get_model_info",
                      "Describe the loaded model: joints, controls, bodies, sensors, cameras and "
                      "keyframes, with their names and ranges.",
                      none,
                      json::array(),
                      [this](const json&) { return GetModelInfo(); }});

    tools_.push_back(
        {"get_state",
         "Read the simulation time and state.",
         {{"include",
           {{"type", "array"},
            {"items",
             {{"type", "string"},
              {"enum", {"joints", "controls", "bodies", "sensors", "contacts"}}}},
            {"description",
             "What to return, default joints and controls. Bodies are world positions and wxyz "
             "quaternions."}}}},
         json::array(),
         [this](const json& args) { return GetState(args); }});

    tools_.push_back({"run",
                      "Run the simulation continuously, in real time.",
                      none,
                      json::array(),
                      [this](const json&) {
                        return TextContent(WithModel([this](mjModel* model, mjData* data) {
                          SetRun(true);
                          return Summary(model, data);
                        }));
                      }});

    tools_.push_back({"pause",
                      "Pause the simulation.",
                      none,
                      json::array(),
                      [this](const json&) {
                        return TextContent(WithModel([this](mjModel* model, mjData* data) {
                          SetRun(false);
                          return Summary(model, data);
                        }));
                      }});

    tools_.push_back({"step",
                      "Advance a paused simulation as fast as possible, by a number of steps or by "
                      "simulated seconds. Default: one step.",
                      {{"steps", {{"type", "integer"}, {"minimum", 1}}},
                       {"seconds", {{"type", "number"}, {"exclusiveMinimum", 0}}}},
                      json::array(),
                      [this](const json& args) { return Step(args); }});

    tools_.push_back({"reset",
                      "Reset the simulation to its initial state, or to a keyframe.",
                      {{"keyframe", {{"type", "string"}, {"description", "Keyframe name."}}}},
                      json::array(),
                      [this](const json& args) { return Reset(args); }});

    const json number_or_array = {
        {"anyOf",
         {{{"type", "number"}}, {{"type", "array"}, {"items", {{"type", "number"}}}}}}};
    tools_.push_back(
        {"set_joints",
         "Set joint positions and/or velocities directly (teleport, ignoring physics and limits). "
         "Maps joint name to a number for hinge (rad) and slide (m) joints. Ball joints take a "
         "wxyz quaternion and 3 velocities; free joints take [x y z qw qx qy qz] and 6 "
         "velocities.",
         {{"positions", {{"type", "object"}, {"additionalProperties", number_or_array}}},
          {"velocities", {{"type", "object"}, {"additionalProperties", number_or_array}}}},
         json::array(),
         [this](const json& args) { return SetJoints(args); }});

    tools_.push_back(
        {"set_controls",
         "Set actuator control inputs, mapping control name to value. Values are clamped to the "
         "control's range if it is limited. They persist until changed or reset.",
         {{"controls",
           {{"type", "object"}, {"additionalProperties", {{"type", "number"}}}}}},
         {"controls"},
         [this](const json& args) { return SetControls(args); }});

    tools_.push_back(
        {"set_speed",
         "Set the playback speed used by run, as a percentage of real time. Picks the nearest "
         "available speed.",
         {{"percent", {{"type", "number"}, {"minimum", 0.1}, {"maximum", 100}}}},
         {"percent"},
         [this](const json& args) { return SetSpeed(args); }});

    const json number = {{"type", "number"}};
    const json view   = {
        {"reset", {{"type", "boolean"}, {"description", "Use the default view of the model."}}},
        {"view",
         {{"type", "string"},
          {"enum", ViewNames()},
          {"description",
           "Look from this side, instead of giving azimuth and elevation. Assumes that the model "
           "faces +x with z up; if it faces elsewhere, use azimuth."}}},
        {"fixed_camera", {{"type", "string"}}},
        {"track_body", {{"type", "string"}}},
        {"lookat",
         {{"type", "array"},
          {"items", number},
          {"minItems", 3},
          {"maxItems", 3},
          {"description", "World point to look at."}}},
        {"distance", {{"type", "number"}, {"exclusiveMinimum", 0}}},
        {"azimuth", {{"type", "number"}, {"description", "Degrees."}}},
        {"elevation",
         {{"type", "number"}, {"description", "Degrees, negative looks down from above."}}}};
    tools_.push_back(
        {"set_camera",
         "Change the viewpoint of the window, e.g. when the user asks to be shown the top or side "
         "view. Use view for a standard direction, fixed_camera for a camera of the model, track_body to follow "
         "a body, or reset for the default view. Otherwise this moves the free camera; omitted "
         "values are kept.",
         view,
         json::array(),
         [this](const json& args) { return SetCamera(args); }});

    json picture          = view;
    picture["width"]      = {{"type", "integer"},
                             {"minimum", 16},
                             {"maximum", kMaxImageSize},
                             {"description", "Off-screen image width. Default 1024."}};
    picture["height"]     = {{"type", "integer"},
                             {"minimum", 16},
                             {"maximum", kMaxImageSize},
                             {"description", "Off-screen image height. Default 768."}};
    picture["include_ui"] = {
        {"type", "boolean"},
        {"description", "Window only: include the side panels. Default false."}};
    picture["max_width"]  = {
        {"type", "integer"},
        {"minimum", 16},
        {"description", "Window only: shrink wider images. Default 1024."}};
    tools_.push_back(
        {"screenshot",
         "Take a picture. Without arguments, it shows the window. With any camera argument (same as "
         "set_camera) or width/height, it is rendered off-screen without changing the window, which "
         "is best for looking from several angles; omitted camera values are those of the window.",
         picture,
         json::array(),
         [this](const json& args) { return Screenshot(args); }});
  }

  json LoadModelFile(const json& args) {
    const std::string path = std::filesystem::absolute(args["path"].get<std::string>()).string();
    if (!std::filesystem::is_regular_file(path)) {
      throw std::invalid_argument("file not found: " + path);
    }
    if (path.size() >= mj::Simulate::kMaxFilenameLength) {
      throw std::invalid_argument("path is too long");
    }

    // same as dropping a file on the window
    const mjModel* old_model = nullptr;
    queue_.Run([&]() -> json {
      old_model          = sim_->m_;
      sim_->load_error[0] = '\0';
      mju::strcpy_arr(sim_->dropfilename, path.c_str());
      sim_->droploadrequest.store(true);
      return nullptr;
    });
    WaitUntilLoaded();

    return TextContent(queue_.Run([&]() -> json {
      // the old model is freed after the new one is created, so the addresses differ
      if (sim_->m_ == old_model) {
        throw std::runtime_error(std::string("could not load model: ") + sim_->load_error);
      }
      mj_forward(sim_->m_, sim_->d_);
      json result    = Summary(sim_->m_, sim_->d_);
      result["file"] = path;
      if (sim_->load_error[0]) { result["message"] = sim_->load_error; }
      return result;
    }));
  }

  json GetModelInfo() {
    return TextContent(WithModel([this](mjModel* model, mjData*) -> json {
      json joints = json::array();
      auto names  = Labels(sim_->jnt_names_);
      auto bodies = Labels(model, mjOBJ_BODY, model->nbody);
      for (int i = 0; i < model->njnt; ++i) {
        json joint = {{"name", names[i]},
                      {"type", JointType(model->jnt_type[i])},
                      {"body", bodies[model->jnt_bodyid[i]]}};
        if (model->jnt_limited[i]) { joint["range"] = Vec(model->jnt_range + 2 * i, 2); }
        joints.push_back(joint);
      }

      json controls = json::array();
      names         = Labels(sim_->actuator_names_);
      for (int i = 0; i < model->nu; ++i) {
        json control = {{"name", names[i]}};
        if (sim_->actuator_ctrlrange_[i]) {
          control["range"] = Vec(model->actuator_ctrlrange + 2 * i, 2);
        }
        controls.push_back(control);
      }

      return {{"file", sim_->filename},
              {"timestep", Num(model->opt.timestep)},
              {"gravity", Vec(model->opt.gravity, 3)},
              {"total_mass", Num(mj_getTotalmass(model))},
              {"joints", joints},
              {"controls", controls},
              {"bodies", bodies},
              {"sensors", Labels(model, mjOBJ_SENSOR, model->nsensor)},
              {"cameras", Labels(model, mjOBJ_CAMERA, model->ncam)},
              {"keyframes", Labels(model, mjOBJ_KEY, model->nkey)}};
    }));
  }

  json GetState(const json& args) {
    const auto include =
        args.value("include", std::vector<std::string>{"joints", "controls"});
    for (const std::string& item : include) {
      Find({"joints", "controls", "bodies", "sensors", "contacts"}, item, "item");
    }

    return TextContent(WithModel([&](mjModel* model, mjData* data) -> json {
      json result = Summary(model, data);
      for (const std::string& item : include) {
        json& out = result[item];
        out       = json::object();
        if (item == "joints") {
          auto names = Labels(sim_->jnt_names_);
          for (int i = 0; i < model->njnt; ++i) {
            const int type = model->jnt_type[i];
            out[names[i]]  = {
                {"position", NumOrVec(data->qpos + model->jnt_qposadr[i], QposDim(type))},
                {"velocity", NumOrVec(data->qvel + model->jnt_dofadr[i], DofDim(type))}};
          }
        } else if (item == "controls") {
          auto names = Labels(sim_->actuator_names_);
          for (int i = 0; i < model->nu; ++i) { out[names[i]] = Num(data->ctrl[i]); }
        } else if (item == "bodies") {
          auto names = Labels(model, mjOBJ_BODY, model->nbody);
          for (int i = 1; i < model->nbody; ++i) {
            out[names[i]] = {{"position", Vec(data->xpos + 3 * i, 3)},
                             {"quaternion", Vec(data->xquat + 4 * i, 4)}};
          }
        } else if (item == "sensors") {
          auto names = Labels(model, mjOBJ_SENSOR, model->nsensor);
          for (int i = 0; i < model->nsensor; ++i) {
            out[names[i]] =
                NumOrVec(data->sensordata + model->sensor_adr[i], model->sensor_dim[i]);
          }
        } else {
          out        = json::array();
          auto geoms = Labels(model, mjOBJ_GEOM, model->ngeom);
          for (int i = 0; i < data->ncon; ++i) {
            const mjContact& contact = data->contact[i];
            json             pair    = json::array();
            for (int geom : contact.geom) {
              pair.push_back(geom >= 0 ? json(geoms[geom]) : json());  // null for flexes
            }
            mjtNum force[6];
            mj_contactForce(model, data, i, force);
            out.push_back({{"geoms", pair},
                           {"position", Vec(contact.pos, 3)},
                           {"distance", Num(contact.dist)},
                           {"normal_force", Num(force[0])}});
          }
        }
      }
      return result;
    }));
  }

  json Step(const json& args) {
    if (args.contains("steps") && args.contains("seconds")) {
      throw std::invalid_argument("give either steps or seconds, not both");
    }
    double todo = 1;
    if (args.contains("steps")) {
      todo = args["steps"].get<double>();
    } else if (args.contains("seconds")) {
      const double timestep = WithModel(
          [](mjModel* model, mjData*) -> json { return static_cast<double>(model->opt.timestep); });
      todo = std::max(std::round(args["seconds"].get<double>() / timestep), 1.0);
    }
    if (!(todo >= 1)) { throw std::invalid_argument("the number of steps must be positive"); }

    // step for a few milliseconds per frame, so that the window stays responsive
    const auto deadline = mj::Simulate::Clock::now() + kStepTimeout;
    double     done     = 0;
    json       result;
    bool       finished = false;
    while (!finished) {
      result = WithModel([&](mjModel* model, mjData* data) -> json {
        if (sim_->run) {
          throw std::runtime_error("the simulation is running, use pause before step");
        }
        const auto  start   = mj::Simulate::Clock::now();
        const char* message = nullptr;
        sim_->scrub_index    = 0;
        while (done < todo && !message && mj::Simulate::Clock::now() - start < kStepBudget) {
          mj_step(model, data);
          ++done;
          message = Diverged(model->opt.disableflags, data);
        }
        sim_->AddToHistory();
        sim_->pending_.ui_update_simulation = true;

        const bool timeout = mj::Simulate::Clock::now() > deadline;
        finished           = done >= todo || message || timeout;
        if (finished) { mj_forward(model, data); }

        json summary          = Summary(model, data);
        summary["steps_done"] = static_cast<std::int64_t>(done);
        if (message) {
          summary["stopped"] = message;
        } else if (done < todo && timeout) {
          summary["stopped"] = "time limit reached, call step again to continue";
        }
        return summary;
      });
    }
    return TextContent(result);
  }

  json Reset(const json& args) {
    return TextContent(WithModel([&](mjModel* model, mjData* data) {
      if (args.contains("keyframe")) {
        sim_->key = Find(Labels(model, mjOBJ_KEY, model->nkey),
                        args["keyframe"].get<std::string>(),
                        "keyframe");

        sim_->scrub_index                   = 0;
        sim_->pending_.load_key             = true;
        sim_->pending_.ui_update_simulation = true;
      } else {
        sim_->pending_.reset = true;
      }
      sim_->Sync();
      return Summary(model, data);
    }));
  }

  json SetJoints(const json& args) {
    return TextContent(WithModel([&](mjModel* model, mjData* data) {
      const auto          names = Labels(sim_->jnt_names_);
      std::vector<mjtNum> qpos(data->qpos, data->qpos + model->nq);
      std::vector<mjtNum> qvel(data->qvel, data->qvel + model->nv);
      std::vector<int>    changed;

      // validate everything before changing anything
      for (const char* key : {"positions", "velocities"}) {
        const bool is_pos = key[0] == 'p';
        const json values = args.value(key, json::object());
        if (!values.is_object()) {
          throw std::invalid_argument(std::string(key) + " must map joint names to values");
        }
        for (const auto& [name, value] : values.items()) {
          const int  i    = Find(names, name, "joint");
          const int  type = model->jnt_type[i];
          const auto x    = ReadNums(
              value, is_pos ? QposDim(type) : DofDim(type), "'" + name + "' in " + key);
          if (is_pos && x.size() >= 4 && mju_norm(x.data() + x.size() - 4, 4) < mjMINVAL) {
            throw std::invalid_argument("the quaternion of '" + name + "' is zero");
          }
          std::copy(x.begin(),
                    x.end(),
                    is_pos ? qpos.begin() + model->jnt_qposadr[i]
                           : qvel.begin() + model->jnt_dofadr[i]);
          changed.push_back(i);
        }
      }
      if (changed.empty()) { throw std::invalid_argument("give positions and/or velocities"); }

      mj_normalizeQuat(model, qpos.data());
      mju_copy(data->qpos, qpos.data(), model->nq);
      mju_copy(data->qvel, qvel.data(), model->nv);
      for (int i : changed) { mj_wake(model, data, mjOBJ_BODY, model->jnt_bodyid[i]); }
      mj_forward(model, data);
      return Summary(model, data);
    }));
  }

  json SetControls(const json& args) {
    const json& values = args["controls"];
    if (!values.is_object() || values.empty()) {
      throw std::invalid_argument("controls must map control names to values");
    }
    return TextContent(WithModel([&](mjModel* model, mjData* data) {
      const auto                          names = Labels(sim_->actuator_names_);
      std::vector<std::pair<int, mjtNum>> updates;
      for (const auto& [name, value] : values.items()) {
        const int i = Find(names, name, "control");
        mjtNum    x = ReadNums(value, 1, "'" + name + "'")[0];
        if (model->actuator_ctrllimited[i]) {
          x = mju_clip(x, model->actuator_ctrlrange[2 * i], model->actuator_ctrlrange[2 * i + 1]);
        }
        updates.emplace_back(i, x);
      }
      json applied = json::object();
      for (const auto& [i, x] : updates) {
        data->ctrl[i] = x;
        mj_wake(model, data, mjOBJ_ACTUATOR, sim_->ctrl_actuator_[i]);
        applied[names[i]] = Num(x);
      }
      mj_forward(model, data);
      json result        = Summary(model, data);
      result["controls"] = applied;
      return result;
    }));
  }

  json SetSpeed(const json& args) {
    const double percent = args["percent"].get<double>();
    if (!(percent > 0)) { throw std::invalid_argument("percent must be positive"); }
    return TextContent(queue_.Run([&]() -> json {
      const auto& speeds = mj::Simulate::percentRealTime;
      const auto  best   = std::min_element(
          std::begin(speeds), std::end(speeds), [percent](float a, float b) {
            return std::abs(std::log(a / percent)) < std::abs(std::log(b / percent));
          });
      sim_->real_time_index = best - std::begin(speeds);
      sim_->speed_changed   = true;
      return {{"percent", Num(*best)}};
    }));
  }

  // apply the camera arguments of set_camera and screenshot to cam
  static void UpdateCamera(const mjModel* model, const json& args, mjvCamera& cam) {
    if (args.value("reset", false)) {
      if (args.size() > 1) {
        throw std::invalid_argument("reset cannot be combined with other camera arguments");
      }
      // same as AlignAndScaleView in simulate.cc
      if (model->vis.global.cameraid >= 0 && model->vis.global.cameraid < model->ncam) {
        cam.type       = mjCAMERA_FIXED;
        cam.fixedcamid = model->vis.global.cameraid;
      } else {
        mjv_defaultFreeCamera(model, &cam);
      }
      return;
    }

    if (args.contains("fixed_camera")) {
      if (args.size() > 1) {
        throw std::invalid_argument("fixed_camera cannot be combined with other camera arguments");
      }
      cam.type       = mjCAMERA_FIXED;
      cam.fixedcamid = Find(Labels(model, mjOBJ_CAMERA, model->ncam),
                            args["fixed_camera"].get<std::string>(),
                            "camera");
      return;
    }

    if (args.contains("view") && (args.contains("azimuth") || args.contains("elevation"))) {
      throw std::invalid_argument("give either view or azimuth and elevation, not both");
    }
    if (cam.type == mjCAMERA_FIXED) {
      mjv_defaultFreeCamera(model, &cam);  // a fixed camera has no lookat or distance to keep
    }
    if (args.contains("track_body")) {
      if (args.contains("lookat")) {
        throw std::invalid_argument("give either track_body or lookat, not both");
      }
      cam.type        = mjCAMERA_TRACKING;
      cam.trackbodyid = Find(Labels(model, mjOBJ_BODY, model->nbody),
                             args["track_body"].get<std::string>(),
                             "body");
      cam.fixedcamid  = -1;
    } else if (args.contains("lookat")) {
      cam.type        = mjCAMERA_FREE;
      cam.trackbodyid = -1;
      cam.fixedcamid  = -1;
    }
    if (args.contains("lookat")) {
      mju_copy3(cam.lookat, ReadNums(args["lookat"], 3, "lookat").data());
    }
    if (args.contains("view")) {
      const View& view = kViews[Find(ViewNames(), args["view"].get<std::string>(), "view")];
      cam.azimuth      = view.azimuth;
      cam.elevation    = view.elevation;
    }
    for (auto [key, field] : {std::pair{"distance", &cam.distance},
                              std::pair{"azimuth", &cam.azimuth},
                              std::pair{"elevation", &cam.elevation}}) {
      if (args.contains(key)) { *field = ReadNums(args[key], 1, key)[0]; }
    }
    if (!(cam.distance > 0)) { throw std::invalid_argument("distance must be positive"); }
  }

  static json DescribeCamera(const mjModel* model, const mjvCamera& cam) {
    if (cam.type == mjCAMERA_FIXED) {
      return {{"fixed_camera", Labels(model, mjOBJ_CAMERA, model->ncam)[cam.fixedcamid]}};
    }
    json result = {{"distance", Num(cam.distance)},
                   {"azimuth", Num(cam.azimuth)},
                   {"elevation", Num(cam.elevation)}};
    if (cam.type == mjCAMERA_TRACKING) {
      result["track_body"] = Labels(model, mjOBJ_BODY, model->nbody)[cam.trackbodyid];
    } else {
      result["lookat"] = Vec(cam.lookat, 3);
    }
    return result;
  }

  json SetCamera(const json& args) {
    if (args.empty()) { throw std::invalid_argument("give at least one argument"); }
    return TextContent(WithModel([&](mjModel* model, mjData*) -> json {
      mjvCamera cam = sim_->cam;
      UpdateCamera(model, args, cam);
      sim_->cam                              = cam;
      sim_->pending_.ui_update_visualization = true;
      return DescribeCamera(model, cam);
    }));
  }

  json Screenshot(const json& args) {
    json camera = args;  // only the camera arguments
    for (const char* key : {"width", "height", "include_ui", "max_width"}) { camera.erase(key); }

    if (camera.empty() && !args.contains("width") && !args.contains("height")) {
      return ImageContent(CaptureWindow(args));
    }
    if (args.contains("include_ui") || args.contains("max_width")) {
      throw std::invalid_argument(
          "include_ui and max_width cannot be combined with camera arguments, width or height");
    }

    const int width  = args.value("width", 1024);
    const int height = args.value("height", 768);
    if (std::min(width, height) < 16 || std::max(width, height) > kMaxImageSize) {
      throw std::invalid_argument("width and height must be from 16 to " +
                                  std::to_string(kMaxImageSize));
    }

    Image image;
    json  view = WithModel([&](mjModel* model, mjData* data) -> json {
      mjvCamera cam = sim_->cam;
      if (!camera.empty()) { UpdateCamera(model, camera, cam); }

      mjvPerturb pert;
      mjv_defaultPerturb(&pert);
      mjvScene scene;
      mjv_defaultScene(&scene);
      mjv_makeScene(model, &scene, mj::Simulate::kMaxGeom);
      std::copy(std::begin(sim_->scn.flags), std::end(sim_->scn.flags), scene.flags);
      mjv_updateScene(model, data, &sim_->opt, &pert, &cam, mjCAT_ALL, &scene);
      image = adapter_->RenderOffscreen(scene, width, height);
      mjv_freeScene(&scene);
      return DescribeCamera(model, cam);
    });

    json content = ImageContent(image);
    content.push_back(TextContent(view)[0]);  // tells which values were used for omitted arguments
    return content;
  }

  // the next frame shown in the window
  Image CaptureWindow(const json& args) {
    const bool include_ui = args.value("include_ui", false);
    const int  max_width  = args.value("max_width", 1024);
    if (max_width < 16) { throw std::invalid_argument("max_width must be at least 16"); }

    auto capture = std::make_shared<std::promise<Image>>();
    auto future  = capture->get_future();
    queue_.Run([&]() -> json {
      adapter_->RequestCapture(std::move(capture), include_ui);
      return nullptr;
    });
    if (future.wait_for(kTaskTimeout) != std::future_status::ready) {
      throw std::runtime_error("the simulate window is not rendering");
    }
    Image image = Shrink(future.get(), max_width);
    if (image.rgb.empty()) { throw std::runtime_error("the simulate window has no visible area"); }
    return image;
  }

  static json ImageContent(const Image& image) {
    std::vector<unsigned char> png;
    if (lodepng::encode(png, image.rgb, image.width, image.height, LCT_RGB)) {
      throw std::runtime_error("could not encode the screenshot");
    }
    return json::array({{{"type", "image"}, {"data", Base64(png)}, {"mimeType", "image/png"}}});
  }

  mj::Simulate*      sim_     = nullptr;  // null until Attach
  McpAdapter*        adapter_ = nullptr;  // null until Attach
  TaskQueue&         queue_;
  std::FILE*         out_;
  std::vector<Tool>  tools_;
  bool               window_requested_ = false;  // only used by the mcp thread
  std::promise<bool> window_needed_;
  std::promise<void> window_attached_;
};

// Reserve stdout for MCP messages: return a stream to the original stdout, and send everything that
// simulate, plugins or libraries print to stdout to stderr instead.
std::FILE* TakeStdout() {
  std::fflush(stdout);
#if defined(_WIN32)
  std::FILE* out = _fdopen(_dup(_fileno(stdout)), "wb");
  _dup2(_fileno(stderr), _fileno(stdout));
#else
  std::FILE* out = fdopen(dup(STDOUT_FILENO), "w");
  dup2(STDERR_FILENO, STDOUT_FILENO);
#endif
  return out;
}

}  // namespace

//------------------------------------------ main --------------------------------------------------

// run event loop
int main(int argc, char** argv) {
  std::FILE* out = TakeStdout();
  if (!out) {
    std::fprintf(stderr, "could not set up stdout\n");
    return 1;
  }

#if defined(__APPLE__) && defined(__AVX__)
  if (rosetta_error_msg) {
    std::fprintf(stderr, "Rosetta 2 is not supported: %s\n", rosetta_error_msg);
    return 1;
  }
#endif

  std::printf("MuJoCo version %s\n", mj_versionString());
  if (mjVERSION_HEADER != mj_version()) {
    mju_error("Headers and library have different versions");
  }

  // serve requests, and wait until the window is needed
  TaskQueue   queue;
  McpServer   server(queue, out);
  std::thread mcp_thread(&McpServer::Serve, &server);
  if (!server.WaitForFirstCall()) {
    mcp_thread.join();
    return 0;
  }

  scanPluginLibraries();

  mjvCamera cam;
  mjv_defaultCamera(&cam);

  mjvOption opt;
  mjv_defaultOption(&opt);

  mjvPerturb pert;
  mjv_defaultPerturb(&pert);

  auto        window  = std::make_unique<McpAdapter>(queue);
  McpAdapter& adapter = *window;
  auto        sim     = std::make_unique<mj::Simulate>(
      std::move(window), &cam, &opt, &pert, /* is_passive = */ false);

  const char* filename = argc > 1 ? argv[1] : nullptr;
  if (filename) { sim->loadrequest = 3; }  // make tools wait for the initial model

  std::thread physics_thread(&PhysicsThread, sim.get(), filename);
  server.Attach(*sim, adapter);
  std::thread watcher_thread(&WatchModelFolder, std::ref(queue), std::ref(*sim), std::cref(adapter));

  // start simulation UI loop (blocking call)
  sim->RenderLoop();
  queue.Close();
  physics_thread.join();
  watcher_thread.join();

  // The mcp thread may be blocked reading stdin, which cannot be interrupted portably, so exit
  // without joining it or destroying anything that it uses.
  std::fflush(nullptr);
  std::_Exit(0);
}
