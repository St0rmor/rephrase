# Rephrase

Rephrase is a desktop app for rewriting a sentence with OpenAI or Claude on
macOS and Windows.

1. Open Rephrase and choose **Settings**.
2. Select a provider, enter its API key, and choose how many rewrites to generate.
3. Type or paste a sentence, select a tone, and click **Rephrase**. You can also
   press **⌘ Return** on macOS or **Ctrl+Enter** on Windows.
4. Click any rewrite to copy it.

The app remembers your tone, provider, and variation count. It stores API keys in
macOS Keychain or Windows Credential Manager. The chosen provider receives the
original sentence when you click **Rephrase**. The app keeps the editor and
results in memory and clears them when you quit.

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

## Run checks

Run these from the project folder. On Windows, use the same Native Tools prompt.
The checks cover rewrite logic and provider request and response fixtures without
API keys.

```sh
cargo test --offline
cargo run --offline -- --check-native
```
