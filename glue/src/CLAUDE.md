Main implementation of the CANsub library socket glue.

All code in here must be MIT licensed.

The code is split into several files to ease maintenance and readability.

```
├── glue
│   ├── include
│   │   └── cansub
│   │       ├── cansub_socket_glue.h                        # Core socket glue
│   │       └── cansub_socket_glue_helpers.h                # Additional glue helpers
│   ├── src                                                 # This folder
│   │    ├── cansub_socket_glue.c                           # Main glue implementation
│   │    ├── cansub_socket_glue_helpers.c                   # Implementation for the helpers in the corresponding header file, if not implemented elsewhere
│   │    ├── cansub_socket_glue_internal.h                  # Internal implementation details
│   │    ├── cansub_socket_glue_os.h                        # OS abstraction layer header
│   │    ├── cansub_socket_glue_posix.c                     # OS abstraction layer implementation for POSIX
│   │    ├── cansub_socket_glue_scan.c                      # Scanning implementation
│   │    └── cansub_socket_glue_win32.c                     # OS abstraction layer implementation for Windows
│   └── thirdparty                                          # Third-party code
│        └── mdns-a569c4759bd47e0f2a7bfc4d4c19620445782806  # mDNS library
```
