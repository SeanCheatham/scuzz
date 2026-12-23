# Scuzz

Scuzz is a programming language and an OS application.
Agents write the language.
The OS generates tools and experiences in Scuzz for a human user.
The user and the OS create each tool together.
The user directs the job, tries the result, and accepts or refuses the behavior.
The first OS interface is a chat window.
That interface can change.
A local model is the default generator.
The OS is for a machine that can run that model.
It can also run an installed host command headlessly when that provider's terms permit the use.
Peer-to-peer networking is later work.
The main network use is encrypted sync across one user's devices.
Users can also chat with other users, share programs, and share selected data.

The current release is the language and its tools.
One toolchain builds, runs, formats, checks, verifies, and packages programs.
The compiler and command-line tools are written in Scuzz.
The standard library includes IO operations and a UI toolkit.
Use properties, fuzzing, mutation, and deterministic simulation to check behavior.
Run a UI program without a display.
Record input and replay it.
Use hot reload to update a running UI.

The chat window keeps messages.
Chat and tools share one workspace.
The chat session creates single-file UI tools with the pinned local model.
Scuzz checks and runs each candidate on Headless before Open becomes available.
The user can open, accept, reject, or revise a tool.
A live session restores every accepted tool.
Host-command detection and the peer network are not in this release.
See [compatibility](docs/compatibility.md) for platforms and
[known gaps](docs/gaps.md) for open work.

## A small example

This Counter displays a number and a button. Each click adds one to the number.

```scala
@main def main: IO[Unit] =
  for {
    count = Signal.make(0)
    label = Signal.map(count, n => s"count = $n")
    _ <- Ui.run(_ => View.column([
      View.text("Counter"),
      View.bindText(label),
      View.button("+1", _ => Signal.set(count, Signal.get(count) + 1))
    ]))
  } yield ()
```

A `Signal` holds a value that can change. The label updates when the count changes.
A `View` describes the interface. `Ui.run` runs it through `IO`.
IO effects include user input and file access.

The commands below create this Counter with verification code.
For an application with pages and saved tasks, see [Studio](examples/studio).

## Install and run

Release packages support Linux x86-64 and macOS Apple Silicon.
Application builds need `clang` and `make`.
Linux also needs the zlib, bzip2, and OpenSSL development packages.
See [host setup](docs/developer-environment.md#required) for package commands.
The installer does not install these tools or libraries.

```bash
curl -fsSL https://github.com/SeanCheatham/scuzz/releases/latest/download/install.sh | sh
export PATH="$HOME/.local/bin:$PATH"
```

The script installs Scuzz under `~/.local/share/scuzz`.
It puts the `scuzz` command in `~/.local/bin`.
Add the `PATH` line to your shell configuration for new terminals.

Create and run a Counter app:

```bash
scuzz new myapp --ui
cd myapp
scuzz run --target headless --exec ""
```

Headless mode runs the interface without a window.
`--exec ""` sends no input events and exits after the first paint.
Omit `--exec` to keep the session active. Send input with `scuzz exec`.

To open a desktop window, set `default_runtime = "desktop"` in `[ui]` in `scuzz.toml`.
Then run `scuzz run`. Linux desktop applications need X11 and its development libraries.
Close the window to exit.

Open the OS chat from a checkout:

```bash
scuzz run examples/os
```

The window keeps each message.
Enter sends the current message.
The same field describes a tool.
Create tool uses that description.
The pinned local model is the default provider.
Settings can select Kimi with a session API key.
When the Settings key is empty, Kimi reads `KIMI_API_KEY` from the process environment.
The session does not download model weights by itself.
Use the green window button to enter full screen.
Package a Finder app with `scuzz package --target macos examples/os`.
The bundle is `examples/os/build/package/host/Scuzz.app`.

For a command-line application, omit `--ui`. Then use `scuzz run`.

## Learn more and contribute

- Open the [Counter walkthrough](https://scuzz.build).
- Run `scuzz docs start` for application instructions.
- Run `scuzz docs language`, `scuzz docs gui`, or `scuzz docs verify` for the technical manual.
- Read [product intent](docs/philosophy.md) and [open work](docs/vision.md).
- Follow [checkout setup](docs/developer-environment.md) to work on Scuzz.
- Report problems through [GitHub issues](https://github.com/SeanCheatham/scuzz/issues).

## License

[Apache-2.0](LICENSE)
