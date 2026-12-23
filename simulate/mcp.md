# simulate_mcp

`simulate_mcp` is the [`simulate`](README.md) app with a built-in
[Model Context Protocol](https://modelcontextprotocol.io) (MCP) server. It opens
the usual window when first used, and lets an AI assistant such as Claude load models, run the
simulation, move joints, drive motors and take screenshots. You can keep using
the mouse and keyboard in the same window at the same time.

## Build

From the root of the repository:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --target simulate_mcp -j 8
```

The program is written to `build/bin/simulate_mcp`. The first build needs
internet access to download dependencies, including
[nlohmann/json](https://github.com/nlohmann/json). To leave `simulate_mcp` out of
the build, configure with `-DSIMULATE_BUILD_MCP=OFF`.

It has only been tested on Linux, and is not part of the Bazel build.

## Connect

### Claude Code

```sh
claude mcp add mujoco -- "/path/to/mujoco/build/bin/simulate_mcp"
```

Restart Claude Code afterwards. The window opens when Claude first uses
one of the tools, not when Claude Code connects. To have a model loaded when the
window opens, add its path to the end of the command.

### Other MCP clients

Most clients use a JSON configuration like this one:

```json
{
  "mcpServers": {
    "mujoco": {
      "command": "/path/to/mujoco/build/bin/simulate_mcp",
      "args": ["/path/to/model.xml"]
    }
  }
}
```

`args` is optional. The client must run on a machine with a display.

### Things to try

- "Load model/humanoid/humanoid.xml, pause, step 1 second and show me a
  screenshot."
- "Show me the top view." "Now from the left, and closer."
- "Reset to the squat keyframe and look at the robot from the side."
- "Set the right knee motor to 0.5, step half a second, and tell me how far the
  knee moved."

## Tools

| Tool             | Arguments                       | What it does                   |
| ---------------- | ------------------------------- | ------------------------------ |
| `load_model`     | `path`                          | Load a model file, replacing the current one |
| `get_model_info` |                                 | List joints, controls, bodies, sensors, cameras and keyframes, with ranges for joints and controls |
| `get_state`      | `include`                       | Read the time and state        |
| `run`            |                                 | Run continuously               |
| `pause`          |                                 | Pause                          |
| `step`           | `steps` or `seconds`            | Advance a paused simulation as fast as possible; one step by default |
| `reset`          | `keyframe`                      | Go back to the initial state, or to a keyframe |
| `set_speed`      | `percent`                       | Set the speed of `run`, from 0.1 to 100 % of real time |
| `set_joints`     | `positions`, `velocities`       | Move joints instantly          |
| `set_controls`   | `controls`                      | Set the actuator inputs        |
| `set_camera`     | see below                       | Change the viewpoint of the window |
| `screenshot`     | see below                       | Return a PNG of the window, or of any other view |

Only `path`, `percent` and `controls` are required.

### Names and units

- Call `get_model_info` first to find the names. Elements without a name are
  called `#0`, `#1`, and so on, by their index.
- Units are those of the model, normally meters, radians and seconds. Camera
  angles are in degrees.
- Quaternions are in `w x y z` order.
- Returned numbers are rounded to 6 significant digits.

### `get_state`

`include` is a list of any of `joints`, `controls`, `bodies`, `sensors` and
`contacts`. The default is `["joints", "controls"]`.

### `set_joints` and `set_controls`

These are easy to mix up:

- `set_joints` teleports. The joint is at the new position immediately, ignoring
  physics and joint limits.
- `set_controls` drives the actuators. The robot then moves physically while the
  simulation runs or steps. Values outside the range of a limited control are
  clamped, and they stay in effect until changed or reset.

Both map names to values:

```json
{"positions": {"knee_right": -0.5}, "velocities": {"knee_right": 0}}
{"controls": {"knee_right": 0.5}}
```

| Joint type       | Position                 | Velocity  |
| ---------------- | ------------------------ | --------- |
| `hinge`, `slide` | 1 number                 | 1 number  |
| `ball`           | `[w, x, y, z]`           | 3 numbers |
| `free`           | `[x, y, z, qw, qx, qy, qz]` | 6 numbers |

If any joint name or value is invalid, nothing is changed.

### `set_camera`

Use one of these:

- `reset: true`: the model's default view.
- `view`: `front`, `back`, `left`, `right`, `top`, `bottom` or `isometric`, for a
  model that faces +x with z up. Replaces `azimuth` and `elevation`, and can be
  combined with `track_body`, `lookat` and `distance`.
- `fixed_camera`: the name of a camera in the model.
- `track_body`: the name of a body to follow. Can be combined with `distance`,
  `azimuth` and `elevation`.
- `lookat` (`[x, y, z]`), `distance`, `azimuth`, `elevation`: move the free
  camera. Omitted values are kept. A negative elevation looks down from above.

### `screenshot`

There are two kinds:

- **Window:** without arguments, it shows the 3D view of the window as the user
  sees it, or the whole window if `include_ui` is true. Images wider than
  `max_width` (1024 by default) are shrunk.
- **Off-screen:** with any argument of `set_camera`, or with `width` or `height`,
  the picture is rendered separately. The view in the window does not change, and
  overlays such as "PAUSE" are left out. The default size is 1024 x 768, the
  maximum 2048 x 2048. Omitted camera values are those of the window, and the
  values used are returned with the image.

The two kinds of arguments cannot be combined. For example, to look from the side
and from above:

```json
{"track_body": "torso", "distance": 4, "view": "right"}
{"track_body": "torso", "distance": 4, "view": "top"}
```

Both kinds are read from OpenGL inside `simulate_mcp`, not from the screen.

## Behavior

- **Repeatable experiments:** use `pause`, `reset`, then `step`. With `run`, the
  result depends on timing.
- **Long steps:** one `step` call stops after about 60 seconds of computing. It
  reports `steps_done`, and can be called again to continue.
- **Failed loads:** the current model stays loaded.
- **Auto reload:** the model is reloaded whenever an `.xml` file in the folder of the
  loaded model is changed, added or removed. Subfolders and other files, such as
  meshes, are not watched. Like the Reload button, this resets the simulation and
  keeps the camera. It is on by default; turn off "Auto reload" in the Option
  section of the left panel to stop it.
- **Closing:** closing the window disconnects the client, and disconnecting the
  client closes the window.

## Troubleshooting

- **"the simulate window is not responding":** the window did not draw a frame for
  30 seconds. Restart `simulate_mcp`. Occasional freezes were seen in testing,
  also with the original `simulate`; there the window was waiting for the graphics
  driver. The cause is not fully understood.
- **"the simulation is running, use pause before step":** `step` only works while
  paused.
- **The client cannot connect:** run `simulate_mcp` in a terminal. It should
  wait for input without opening a window, and errors are printed there.

## How it works

The client starts `simulate_mcp` and exchanges JSON-RPC messages with it, one per
line, over stdin and stdout. The main thread waits for the first tool call before
it creates the window. Everything that `simulate` normally prints to stdout
goes to stderr instead.

| Thread  | Job                                                     |
| ------- | ------------------------------------------------------- |
| main    | `Simulate::RenderLoop`, draws the window (unchanged)    |
| physics | `PhysicsThread` from `main.cc`, steps the model (unchanged) |
| mcp     | Reads requests and writes responses                     |
| watcher | Checks the `.xml` files for "Auto reload"               |

The mcp and watcher threads never touch the simulation directly. They put tasks in a queue,
and `McpAdapter`, a small subclass of `GlfwAdapter`, runs them in `PollEvents()`.
That is where mouse and keyboard events are handled: on the main thread, with
`Simulate::mtx` locked. Off-screen screenshots are rendered there too. Screenshots
of the window are read in `SwapBuffers()`, just before a finished frame is shown.

[`simulate_mcp.cc`](simulate_mcp.cc) includes `main.cc` to reuse its model loading
and physics loop.

### Adding a tool

In `simulate_mcp.cc`, add an entry to `McpServer::AddTools()` with a name, a
description, the arguments as JSON Schema, the required arguments, and a function
to call. Access the model and data only inside `WithModel(...)`, which runs your
code on the main thread. To report an error, throw an exception; its message is
sent to the client.
