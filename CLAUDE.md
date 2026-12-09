This is the root folder for the C/C++ SDK for CANsub. The primary goal of the library is to ease the workflow for integrating the CANsub hardware CAN interface into third-party projects or applications, independent of their programming language.

An LLM-friendly overview of the CANsub hardware can be found at:

* [CANsub 2](https://canlogger.csselectronics.com/cansub-docs/cansub2/llms.txt)
* [CANsub 4](https://canlogger.csselectronics.com/cansub-docs/cansub4/llms.txt)

If unable to access the above links, ask the user to provide the all-in-one LLM-friendly offline file instead (`CANsub.2 AI Docs` or `CANsub.4 AI Docs`).

The overview may be out of date. When the overview and the behavior of a device disagree, the device is correct.

## Project layout

```
├── docs                    # Auxiliary documentation.
├── include
│   └── cansub
│       └── cansub_ffi.h    # The C-API for the CANsub library.
└── src                     # Source code for the core library.
```

First-party code is all code in this repository except the third-party code under `src/thirdparty`: the public header in `include`, the core library in `src/src`, the socket glue in `glue`, the examples in `examples` and the build files. Third-party code keeps its own style and is never changed to follow the rules below.

## Building

The build uses CMake, and all dependencies are included in `src/thirdparty`:

```sh
cmake -S . -B build
cmake --build build -j
```

* This builds a static library that bundles the third-party code (`libcansub.a`, `cansub_static.lib` with MSVC) and a shared library (`libcansub.so`, `cansub.dll` on Windows).
* Use a build directory of your own. `cmake-build-debug` and `cmake-build-release` belong to the CLion IDE.
* The header must be consumable from C11 and C++11.
* The C code has C11 as the baseline.

## Coding style

* Every first-party file ends with exactly one newline: The last line is terminated, and no empty lines follow it.
* First-party C code has a single exit per function. Set a result variable and leave a `do { ... } while (0);` block with `break` instead of returning early. Clean up and return once, after the block.
* Argument NULL checks go first inside the `do { ... } while (0);` block. An early `return` before the block is allowed for these checks only, but not preferred.
* Lines are at most 120 columns. If a function call, declaration or definition does not fit, break after the opening parenthesis and put each argument or parameter on its own line, indented one level (4 spaces) from the start of the statement. The closing parenthesis follows the last argument or parameter, never on a line of its own:

  ```c
  result = cansub_http_response_header_first(
      &stream->upgrade_response,
      data,
      "Sec-WebSocket-Accept",
      tmp,
      sizeof(tmp));
  ```

## Licensing

* The library is MIT licensed, see `LICENSE`. Every first-party source file, including generated ones, starts with an `SPDX-License-Identifier: MIT` comment in the comment syntax of its language.
* Third-party code under `src/thirdparty` keeps its own licenses, and its notices are collected in `THIRD_PARTY_NOTICES.md`. See `src/thirdparty/CLAUDE.md`.

## Library interface

* The library only trusts a single TLS certificate, which is embedded at build time from the file named by the CMake cache variable `CANSUB_ROOT_CERT`. It does not use the system trust store. There should never be a need to change this certificate, as all CANsub devices use the same root certificate.
* The library is built as sans-IO. It handles TLS, HTTP, WebSocket and HDLC framing and CAN frame serialization, but it never touches a socket. The caller or glue code is responsible for the rest, including:

  * Opening the connections and moving bytes between them and the library. The device only supports IPv4, so the connections must use an IPv4 address.
  * Determining if the channels are still open, e.g. via TCP keep-alive.
  * Ensuring the correct port is used.
  * Building and parsing the JSON bodies of REST requests and responses.

* The library uses up to two transport channels at the same time, one per stream, each a TCP connection. This applies over both USB and Ethernet, as the device exposes a network interface over USB using CDC-NCM:

  * The data stream carries the CAN frames over WebSockets.
  * The control stream carries out-of-band control data over an HTTP REST API. It may request a new connection after its previous one ended.
