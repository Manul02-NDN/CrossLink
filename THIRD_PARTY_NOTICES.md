# Third-party notices — CrossLink ULAC-256 Edition

CrossLink (engine, virtual audio drivers, Studio UI, tools and tests) and the ULAC-256 codec (`libulac256`) are original
code written for this project. They link only against the operating system:

* **macOS:** libSystem, libc++ (`/usr/lib`), CoreFoundation, CoreAudio, AudioToolbox, Cocoa/AppKit, CoreGraphics,
  CoreText, IOKit (`/System/Library/Frameworks`).
* **Windows:** kernel32, user32, gdi32, ws2_32, iphlpapi, ole32, avrt, winmm, d2d1, dwrite, shcore, advapi32 (Windows SDK
  import libraries); kernel driver: portcls, ks, ntoskrnl (WDK).

## Third-party components

| Component | License | Where | Why |
|---|---|---|---|

None. No third-party source code, binary library, SDK header or driver is included or linked.

## Interfaces implemented from public documentation

* **CoreAudio AudioServerPlugIn** (`AudioServerPlugIn.h`, part of the macOS SDK): the HAL driver implements the
  documented COM-style interface; no Apple sample code (e.g. *NullAudio*) is copied.
* **ASIO host interface (Windows bridge):** the `IASIO` vtable layout is declared in the project's own header from the
  publicly documented binary interface. No file of the Steinberg ASIO SDK is used or redistributed.
* **WaveRT / PortCls (Windows kernel driver):** built against Microsoft's WDK headers (part of the Windows build tools,
  not redistributed).

## Sanitizer builds only

`-DCROSSLINK_ASAN=ON` links the compiler's AddressSanitizer runtime (`libclang_rt.asan_*`, LLVM, Apache-2.0 WITH
LLVM-exception). It is a toolchain library for test builds and is never part of a release build.

## License policy

Allowed when justified and listed above: MIT, BSD-2/3-Clause, Apache-2.0, ISC, Zlib, CC0.
Not allowed: GPL, LGPL, AGPL (any version) and proprietary SDKs with closed commercial terms or signed agreements
(Steinberg ASIO/VST SDK files, commercial Qt, JUCE, third-party binary drivers).
`scripts/check_license_compliance.sh` / `.ps1` enforce this in ctest.
