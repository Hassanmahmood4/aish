# aish

An AI-assisted Linux shell, written from scratch in C.

aish is a working command-line shell: it reads commands, starts processes and connects them with pipes, using the system calls an operating system course covers. On top of that, an AI mode turns plain English into a shell command with a small language model that runs locally. The AI only suggests; every command is checked, confirmed by you, and run by the shell's own `fork` and `exec` code.

```
aish:~/aish$ ai: list all .c files in this folder
Asking qwen2.5-coder:3b ...
Suggested: ls *.c
Run it? [y/N] y
aish.c  aish-gui.c
```

Built as the semester project for the Operating Systems Lab at PAF-IAST.

## Architecture

![aish architecture](docs/architecture.svg)

The shell runs in an Ubuntu virtual machine. The model runs in Ollama on the host machine, and the two talk over HTTP. Typed commands go straight from the parser to the executor; AI requests pass through the model and the safety check first.

## Features

The shell was built in five phases, each based on an operating systems concept.

| Phase | What it does | System calls and interfaces | OS concept |
| --- | --- | --- | --- |
| 1. Core shell | Runs programs; built-ins `cd`, `history`, `help`, `exit` | `fork`, `execvp`, `waitpid` | Process creation |
| 2. Pipes and redirection | `ls \| grep c`, `>`, `>>`, `<`, `2>`, `2>&1` | `pipe`, `dup2`, `open` | IPC, file descriptors |
| 3. Job control | Ctrl+C, Ctrl+Z, `&`, `jobs`, `fg`, `bg` | `sigaction`, `setpgid`, `tcsetpgrp`, `kill` | Signals, process groups |
| 4. System information | `sysinfo`: CPU, memory, uptime, load, processes | `/proc/stat`, `/proc/meminfo`, `/proc/[pid]` | The `/proc` filesystem |
| 5. AI mode | `ai: <request>` suggests a command | libcurl HTTP, then `fork` and `exec` | Client-server IPC, protection |

Commands can be chained into lists: `a && b` runs `b` only if `a` succeeded, `a || b` only if it failed, and `a ; b` always. The shell decides from each command's exit status, read with `waitpid` and `WEXITSTATUS`, and Ctrl+C stops the rest of a list. The shell also expands `*`, `?`, `~` and `$VAR`, and supports quoted arguments.

## AI mode and safety

![AI mode flow](docs/ai-flow.svg)

- The request goes to the model with a few example question-and-answer turns, which keep a small model's answers in the right format.
- It also sends context: the current folder (`getcwd`), the files in it (`opendir`, `readdir`) and the last eight commands. The model can then work out what "this" or "the file you made" means, and it is told to ask for a name rather than guess one.
- The reply is reduced to a single command: markdown fences, prompts and extra text are removed.
- Commands that match the blocklist are refused outright, including `rm -rf /`, `mkfs`, `dd if=`, `sudo`, `shutdown` and `reboot`. A suggested `&&` chain is checked as a whole, so one dangerous part blocks all of it.
- A command that deletes, moves or overwrites files (`rm`, `rmdir`, `mv`, `> file`, `find -delete`) is checked first: aish lists each file or folder it would change and asks you to type `yes` in full. If none of the named files exist, it says so and runs nothing.
- Anything else runs only after you answer `y`. Ctrl+C cancels a request while it waits for the model.

## GUI

`aish-gui` is an optional GTK 3 window. It runs the unchanged `aish` inside a real terminal (VTE), so typing, Ctrl+C and Ctrl+Z work as usual, and adds:

- live CPU and memory bars, uptime and process count, read from `/proc` every second
- a list of the processes aish has started and their state (running, sleeping, stopped), from `/proc/[pid]/stat`
- an "Ask the AI" box that sends `ai: <request>` to the shell
- buttons for `sysinfo`, `jobs`, `history`, `help`, Ctrl+C, Ctrl+Z, `fg`, `bg` and clearing the screen
- copy and paste with Ctrl+Shift+C and Ctrl+Shift+V, the Mac Command key (Cmd+C and Cmd+V in a UTM virtual machine), a right-click menu, or the Copy and Paste buttons

Typing `exit` in the shell closes the window.

## Requirements

- Linux (developed on Ubuntu ARM64 in UTM)
- gcc and the libcurl development files
- For the GUI: GTK 3 and VTE development files
- For AI mode: [Ollama](https://ollama.com) with the `qwen2.5-coder:3b` model, on the same machine or reachable over the network

```bash
sudo apt install build-essential libcurl4-openssl-dev
sudo apt install libgtk-3-dev libvte-2.91-dev    # GUI only
```

## Build and run

```bash
gcc -Wall -Wextra -o aish aish.c -lcurl
./aish
```

GUI (build `aish` first; both must be in the same folder):

```bash
gcc -Wall -Wextra -o aish-gui aish-gui.c $(pkg-config --cflags --libs gtk+-3.0 vte-2.91)
./aish-gui
```

## Setting up the model

On the machine that runs Ollama:

```bash
ollama pull qwen2.5-coder:3b
```

If the model runs on another machine, such as the host of a virtual machine, let Ollama accept network connections and restart it. On macOS:

```bash
launchctl setenv OLLAMA_HOST 0.0.0.0
```

aish reads two optional environment variables:

| Variable | Default | Meaning |
| --- | --- | --- |
| `AISH_HOST` | `http://192.168.64.1:11434` | Ollama address (the macOS host as seen from a UTM VM) |
| `AISH_MODEL` | `qwen2.5-coder:3b` | Model name |

```bash
AISH_HOST=http://localhost:11434 ./aish
```

The request asks Ollama for a 2048-token context and to unload the model after two idle minutes, which keeps memory use to about 2.5 to 3 GB while it answers.

## Examples

```
ls -l | grep .c | wc -l
echo hello > out.txt
cat < out.txt
ls nothing 2> errors.txt
sleep 40          (then Ctrl+Z, jobs, bg, fg)
sleep 30 &
mkdir -p backup && cp *.c backup/ && ls backup
cd nofolder || echo "no such folder"
date ; uptime
sysinfo
sysinfo | grep Memory
ai: show free disk space
ai: count the files in this folder
ai: find a file named notes.txt in my home folder
```

## Limitations

- No subshells, `$( )` command substitution or scripting.
- A small local model can still suggest a wrong command. Read the `Suggested:` line before answering `y`.
- History is kept in memory only, for the current session.

## Author

Hassan Mahmood, BS Computer Engineering, PAF-IAST. Operating Systems Lab project, submitted to Mr. Talha Badar.
