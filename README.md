# Rephrase

Rephrase is a desktop app for quickly rephrasing a sentence while you write.
It gives you several alternatives to compare and lets you copy the one that fits
with a single click. It runs on macOS, Windows, and Linux.

![Rephrase on macOS with the original sentence, tone buttons, and four rewrite alternatives](docs/rephrase-macos.png)

## Features

- **Multiple rewrites.** Choose how many alternatives to generate in Settings,
  from 1 to 10. Click any result to copy it to the clipboard.
- **Six tones.** Switch between Natural, Formal, Casual, Academic, Concise, and
  Friendly using the buttons below the input.
- **Expandable input.** The editor starts at one line and grows as your text wraps.
- **OpenAI or Claude.** Choose a provider and use your own API key. Rephrase
  remembers your provider, tone, and result count.

## Quick start

1. Open Rephrase and choose **Settings**.
2. Select a provider, enter its API key, and choose how many rewrites to generate.
3. Type or paste a sentence, select a tone, and click **Rephrase**. You can also
   press **⌘ Return** on macOS or **Ctrl+Enter** on Windows and Linux.
4. Click any rewrite to copy it.

Rephrase stores API keys in macOS Keychain, Windows Credential Manager, or the
Linux system keyring through Secret Service. The selected provider receives your
text when you click **Rephrase**. The editor and results clear when you quit.

## Build on macOS

Install Rust 1.87 or newer and the Xcode Command Line Tools. The Cargo project
uses no third-party dependencies. Rust handles request construction and tone rules.
The macOS layer provides the window, clipboard, HTTPS transport, and Keychain.

```sh
./macos/build-app.sh
open target/Rephrase.app
```

The build produces a locally signed app for your Mac's architecture.

## Build on Windows

Install Rust 1.87 or newer with the MSVC toolchain, Visual Studio 2022 Build Tools
with **Desktop development with C++**, and a Windows 10 or 11 SDK. From the
**x64 Native Tools Command Prompt for VS 2022**, run these commands in the
project folder on a 64-bit Windows PC:

```bat
cargo build --offline --locked --release
target\release\rephrase.exe
```

The release executable opens directly to the app window. On systems without the
Visual C++ runtime, install the Microsoft Visual C++ Redistributable for x64.
The Windows workflow uploads `rephrase.exe` as an artifact after its checks pass.

## Build on Linux

Install Rust 1.87 or newer and the GTK 4, libsecret, libcurl, and cJSON development
packages. On Ubuntu 24.04, run these commands from the project folder:

```sh
sudo apt install build-essential pkg-config libgtk-4-dev libsecret-1-dev libcurl4-openssl-dev libcjson-dev
cargo build --offline --locked --release
./target/release/rephrase
```

Run the app from a desktop session with an unlocked Secret Service keyring,
such as GNOME Keyring or KWallet with Secret Service enabled. On Ubuntu, install
`gnome-keyring` if your session lacks a keyring provider.

The Linux workflow targets Ubuntu 24.04 on x64 and uploads the release executable
in a `.tar.gz` archive. The executable uses the system libraries listed above.

## Run checks

Run these from the project folder. On Windows, use the same Native Tools prompt.
The checks cover rewrite logic and provider request and response fixtures without
API keys.

```sh
cargo test --offline
cargo run --offline -- --check-native
```
