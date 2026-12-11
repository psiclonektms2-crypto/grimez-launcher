# GrimeZ Launcher

Lightweight, zero-dependency native Win32 C++ game patcher and auto-updater for the **grimeZ Community** (`https://grimez.eu/metin2`).

## Features

- **Zero external DLL dependencies** — built purely on standard Win32, WinINet, and GDI APIs.
- **6-thread parallel HTTPS Keep-Alive downloader** with automatic CRC32 integrity verification (`manifest.json`), cache-busting, and automatic retry on transient network errors.
- **Clean standalone installation** — installs into `.\GrimeZ_Metin2\` with an optional Desktop shortcut so it never clutters the user's Downloads or Desktop folder.
- **Atomic file replacement** — downloads to `.part` temporary files before swapping into place.
- **Least privilege (`asInvoker`)** — requires no administrator elevation.

## Building from Source (Windows / MSVC)

Open an **x86 Native Tools Command Prompt for VS 2022** and run:

```cmd
cd src
rc /nologo GrimeZLauncher.rc
cl /nologo /O2 /MT /EHsc /DUNICODE /D_UNICODE GrimeZLauncher.cpp GrimeZLauncher.res ^
   /Fe:GrimeZLauncher.exe /link /SUBSYSTEM:WINDOWS /DYNAMICBASE /NXCOMPAT ^
   /MANIFEST:EMBED /MANIFESTUAC:"level='asInvoker' uiAccess='false'" ^
   wininet.lib user32.lib gdi32.lib shell32.lib ole32.lib
```

## Code Signing Policy

Free code signing provided by [SignPath.io](https://signpath.io/), certificate by [SignPath Foundation](https://signpath.org/).

- **Committers & Reviewers:** `@psiclonektms2-crypto` (grimeZ Community maintainers)
- **Approvers:** `@psiclonektms2-crypto`
- **Build & Signing Process:** All official binaries are built reproducibly via GitHub Actions from this public repository (`.github/workflows/build.yml`).

## Privacy Policy

This application does **not** collect, store, or transmit any personal data, telemetry, analytics, or hardware identifiers. It only connects over HTTPS to `https://grimez.eu/patch/` to fetch `manifest.json` and download/verify game client files.

## License

Released under the [MIT License](LICENSE).
