# Rephrase

Rephrase is a macOS desktop app for rewriting a sentence with OpenAI or Claude.

1. Open Rephrase and choose **Settings**.
2. Select a provider, enter its API key, and choose how many rewrites to generate.
3. Type or paste a sentence, select a tone, and click **Rephrase** or press **⌘ Return**.
4. Click any rewrite to copy it.

The app remembers your tone, provider, and variation count. It stores API keys in
macOS Keychain. The chosen provider receives the original sentence when you click
**Rephrase**. The app keeps the editor and results in memory and clears them when
you quit.

## Build on macOS

Install Rust 1.87 or newer and the Xcode Command Line Tools. The Cargo project
uses no third-party dependencies. Rust handles request construction and tone rules.
The macOS layer provides the window, clipboard, HTTPS transport, and Keychain.

```sh
./macos/build-app.sh
open target/Rephrase.app
```

The build produces a locally signed app for your Mac's architecture. To check the
rewrite logic and both provider request and response fixtures without API keys:

```sh
cargo test --offline
cargo run --offline -- --check-native
```
