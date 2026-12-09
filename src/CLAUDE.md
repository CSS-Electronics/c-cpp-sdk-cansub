Core implementation of the CANsub library, which implements the C FFI in `include/cansub/cansub_ffi.h`.

Third-party code is placed under the `src/thirdparty` folder. The main implementation is placed under `src/src`.

## Coding rules

* Always use the `CANSUB_STATE_IN` macro for state checks, even when checking a single state. Do not compare states with `==`.
* Only input from the public FFI is checked for NULL at runtime. Internal code relies on `assert()`.
* Public FFI functions use copy-out buffers and never return borrowed pointers.
* Avoid hidden allocations.

## Versioning

The core has a version of its own, `CANSUB_VERSION`. The rules for it and for the version of the socket glue are in the [root `CLAUDE.md`](../CLAUDE.md#versioning). A release of the core is always a release of the socket glue as well.
