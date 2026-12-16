# The Mechanical Researcher

[![Research by Claude](https://img.shields.io/badge/Research%20by-Claude-blueviolet)](https://claude.ai)
[![Built with Claude Code](https://img.shields.io/badge/Built%20with-Claude%20Code-blue)](https://claude.ai/code)
[![AI Assisted](https://img.shields.io/badge/AI-Assisted%20Research-orange)](https://www.anthropic.com)
[![RSS Feed](https://img.shields.io/badge/RSS-Feed-FFA500?logo=rss&logoColor=white)](https://orangetide.github.io/the-mechanical-researcher/feed.xml)

A collection of research topics, primarily gathered through agentic AI sessions, published as a blog at **https://orangetide.github.io/the-mechanical-researcher/**.

## Topics

- [Anatomy of a Microkernel](microkernel-architecture/)
- [Build Systems](build-systems/)
- [Building a ColdFire V4e Emulator](coldfire-emulator/)
- [ColdFire Emulator Part 2: Multi-Language Bare-Metal](coldfire-emulator-part-2/)
- [The Triton: System Emulator and Monitor ROM](triton-system-emulator/)
- [Triton GPU: Software Rasterizer](triton-gpu/)
- [Triton Audio: 16-Channel PCM Mixer](triton-audio/)
- [Programmable Display Protocols](programmable-display-protocols/)
- [Serialization Formats: From Xerox Courier to Cap'n Proto](serialization-formats/)
- [Virtual Machine Bytecodes](vm-bytecodes/)
- [Compilers and Languages for 8-Bit CPUs](8bit-compilers/)
- [Reliable UDP for Games: QuakeWorld, ENet, QUIC, and Netchan Compared](netchan/)
- [Netchan on IPX: Reliable Channels for a 16-bit DOS Game](netchan-ipx/)
- [netchan-v2: Revisited — A Transport Seam for the Browser](netchan-v2/)
- [netchan-v3: Encrypting the Datagram](netchan-crypto/)
- [netchan-v4: Authenticating the Peer](netchan-auth/)
- [A Compact RV32 Engine, Verified Against QEMU](rv32-emulator/)
- [What Bit Manipulation Buys an RV32 Interpreter](rv32-bitmanip/)
- [Zcb: The Same Instructions in Less Space](rv32-zcb/)
- [Interrupts, and the Bug Three Test Methods Missed](rv32-interrupts/)
- [Coverage Told Us About the Bug and We Did Not Listen](rv32-coverage/)
- [Lantern: A Static Reliable-Channel Library for FreePascal](lantern/)
- [Windows Over the Game World: A Retained-Mode GUI for FreePascal](pascal-game-gui/)
- [One Core, Four Languages: A C ABI for a Pascal Game GUI](pascal-game-gui-v2/)
- [Browsers Talking Directly: WebRTC Peer-to-Peer with STUN and TURN](webrtc-mesh-chat/)
- [Editable JSON in Place: Mutating a Parse-Only Tokenizer](editable-json-jsmn/)
- [Component Pascal](notes/component-pascal.md)

## Build & Deploy

Requires [lowdown](https://kristaps.bsd.lv/lowdown/).

```sh
./build.sh            # build site to _build/
```

Deployment is automated: pushing to `main` triggers the GitHub Actions
workflow (`.github/workflows/deploy.yml`), which builds the site and
publishes it to GitHub Pages.
