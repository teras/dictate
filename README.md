# dictate

Dictation for the Linux desktop and for Windows, on your own computer. Nothing leaves the machine. It is written in C, and its messages are in English or in Greek. It has two parts, and the first stands without the second:

- **dictate-server** has the speech model and writes down what it is sent, for any program that asks. The model is loaded when somebody asks and leaves the graphics card 15 minutes after the last.
- **dictate** is a small Wayland window that shows the text while you speak, and then types it into the window where you were.

The programs, ready to run, are in the [releases](https://github.com/teras/dictate/releases). The model is not in them: it is a file of 2.4 GB (Apache-2.0), [cohere-transcribe-2.0-Q8_0.gguf](https://huggingface.co/handy-computer/cohere-transcribe-2.0-gguf/resolve/main/cohere-transcribe-2.0-Q8_0.gguf).

## Windows

For Windows 11, with a graphics card that has Vulkan and 2.2 GB free. It should also run on Windows 10, from version 1903 on, but it has not been tried there.

1. Unzip `dictate-0.1-windows.zip` into a folder, and put the model in the same folder, beside `dictate.exe`.
2. Start `dictate.exe`. It is not signed, so Windows may warn that it does not know who made it. It stays beside the clock, as a green dot.
3. Click the dot, then "Languages, words and marks", and choose the language that you speak. It is English until then.
4. Where you want to write, press **Ctrl+Alt+Space** and speak. Enter, or Ctrl+Alt+Space again, writes the text there and presses Enter; Ctrl+Enter writes it without Enter; Esc cancels. Another shortcut is chosen in the same page as the language.

It writes by the clipboard, which then gets back what it had. It does not start with Windows by itself: for that, put a shortcut to it in the folder that Win+R, `shell:startup` opens. The words, the marks and the languages are in `%APPDATA%\dictate`.

`make windows` builds it on Linux, as `gen/windows/dictate.exe`, with MinGW-w64 and what the server needs.

## Linux, from the release

`dictate-0.1-linux.zip` is for x86-64 with AVX2, from Ubuntu 22.04 and Debian 12 on (glibc 2.31, Wayland 1.20, a driver for Vulkan). What it does goes by the desktop:

- **KDE Plasma 6.8 or newer**: everything. The text is typed where you were.
- **An older Plasma, or another desktop with wlr-layer-shell**: the window opens, and the text is left in the clipboard, for you to paste.
- **GNOME, or X11**: there is no window. `dictate -t`, in a terminal, and the server work.

In the folder where you unzipped it:

```
install -Dm 755 -t ~/.local/bin dictate dictate-server
install -Dm 644 -t ~/.config/systemd/user service/*
systemctl --user daemon-reload
systemctl --user enable --now dictate-server.socket dictate-typist.service
curl -L --create-dirs -o ~/.local/share/dictate/cohere-transcribe-2.0-Q8_0.gguf \
  https://huggingface.co/handy-computer/cohere-transcribe-2.0-gguf/resolve/main/cohere-transcribe-2.0-Q8_0.gguf
```

Then give a shortcut to `dictate`, and see [The window](#the-window) for its `.desktop` file.

## Use

```
dictate              speak, then Enter (or dictate again) types the text and presses Enter
                     Ctrl+Enter types it without Enter, Esc cancels
dictate -t           the same in the terminal: the text is printed and copied
dictate FILE         transcribe an audio file, anything that ffmpeg reads
```

Click in the text and the next words go there. Select a part of it and they replace it; Ctrl+C copies it and Ctrl+X cuts it. Pause closes the microphone until you go on. The window is moved by its top line.

## The server

It needs the model, a file of 2.4 GB (Apache-2.0):

```
curl -L --create-dirs -o ~/.local/share/dictate/cohere-transcribe-2.0-Q8_0.gguf \
  https://huggingface.co/handy-computer/cohere-transcribe-2.0-gguf/resolve/main/cohere-transcribe-2.0-Q8_0.gguf
make dictate-server install-server
```

It is [Cohere Transcribe 2.0](https://huggingface.co/CohereLabs/cohere-transcribe-2.0), which knows Arabic, Chinese, Dutch, English, French, German, Greek, Italian, Japanese, Korean, Polish, Portuguese, Spanish and Vietnamese, run by [transcribe.cpp](https://github.com/handy-computer/transcribe.cpp) with Vulkan. It has 2.2 GB of the graphics card while it is loaded. `DICTATE_MODEL` says where the file is, when it is elsewhere.

The build clones transcribe.cpp at a fixed commit, and needs CMake, Ninja, a C++ compiler, glslc and the headers of Vulkan and SPIR-V.

**http://127.0.0.1:8611/admin** is the page of the user, from this computer alone:

- The language of the page and of the messages, at its top: English, until you choose Greek.
- The language that you speak: English, until another is chosen. With a second one, the model finds by itself which is spoken.
- The words that the model does not know, as the names of your programs: each as it is written, and all the ways that it is heard. Capitals and Greek accents do not matter. They are in `~/.config/dictate/words.txt`, one to a line: `Zorbel = ζόρμπελ, sorbell`.
- The marks that are said by their name, and the emoji. They are in `~/.config/dictate/marks.txt`, one to a line. There are none until you add them; `marks.txt` here has some for Greek, as an example: `... = τελίτσες, τελείτσες | οι, τις, τρεις, *ες`. After the `|` are the words that show, just before the name, that you talk about the mark itself; `*ες` is any word that ends so, and a line that begins with `|` has the words for all the marks.

Another program asks it as it would ask whisper.cpp's `whisper-server`, with a WAV of 16 kHz, one channel, 16 bits:

```
curl -F file=@speech.wav http://127.0.0.1:8611/inference      {"text": "...", "segments": [{"text": "..."}]}
```

One that shows the text while somebody speaks sends all of it again each time, from the beginning: the server keeps the sentences that are over, and hears only what comes after them. All the segments but the last are such sentences, and will not change: the window has them bright, and what may still change grey. `GET /` says that the server is there, and loads nothing.

systemd holds the address (`service/dictate-server.socket`) and starts the program when somebody comes; when its model has gone, the program ends too. What is different on your computer goes in a drop-in: `systemctl --user edit dictate-server`. `DICTATE_KEEP_MODEL` is for how many seconds the model stays.

## The window

```
make
make test
make install         # to ~/.local/bin
```

In Greek a question is most often a statement in another tone, which the model does not hear: it ends it with a full stop. With the marks of the example, say «ερωτηματικό» after it, at once or when you see that the mark is missing, and the full stop becomes «;». In the same way «θαυμαστικό» gives «!», and «τελίτσες» gives «...». When the word before shows that you talk about the mark itself («το ερωτηματικό», «βάζει ερωτηματικό»), it stays a word. An emoji is written wherever you say its name: «emoji χαμόγελο» gives 😊. All these are in the admin page, for any language.

It needs Wayland, FreeType, Fontconfig, libsystemd, xkbcommon, libei, wayland-protocols and plasma-wayland-protocols, and a dictate-server (another one by `DICTATE_URL`).

`service/dictate-typist.service`, copied to `~/.config/systemd/user`, keeps the connection with the desktop portal open, so that KDE asks once in every login. The text is given whole, by libei, to a field that takes it (KDE Plasma 6.8 or newer); where there is none, as in programs of X11, it is left in the clipboard with a notice.

The text goes to the window that was in front when the dictation began, which is brought to the front again. KWin lets a program do that only if its `.desktop` file, `~/.local/share/applications/dictate.desktop`, has the line `X-KDE-Wayland-Interfaces=org_kde_plasma_window_management`; without it the text goes to whatever is in front at the end.

`protocols/wlr-layer-shell-unstable-v1.xml` is the Wayland protocol of wlroots, with its own licence inside.

## Licence

GPL, version 3 (`LICENSE`). transcribe.cpp and ggml, which are inside the programs of the release, are under the MIT licence.
