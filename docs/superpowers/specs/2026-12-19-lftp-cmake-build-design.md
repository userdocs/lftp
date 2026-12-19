# CMake Build for `lftp` — Design

**Status:** Approach and scope approved 2026-12-19. Runs as its own milestone (2b), after Milestone 2 and before Milestone 3.

## Intent

Add a CMake build next to the existing Autotools build. The assumed reason, not confirmed by the user: other C/C++ projects should be able to consume `liblftp-api` with `find_package(lftp)`, and the repeated developer builds (static, modules, no API, sanitizers, clang-tidy) should be named presets.

## Goals

- `cmake --preset static && cmake --build --preset static && ctest --preset static` works on Ubuntu 26.04 from a clean checkout, without running `bootstrap`.
- The same programs, libraries, modules, data files and translations are installed to the same places as with Autotools.
- An external project can link the installed API with `find_package(lftp CONFIG REQUIRED)` and the target `lftp::api`.
- A gate fails when the two builds list different source files or produce different configuration macros.

## Non-Goals

- Removing Autotools. It stays the reference build for packagers, release tarballs and upstream merges.
- Platforms other than Linux/glibc. musl, macOS and BSD come later. CMake stops with a clear error on other systems.
- SOCKS, DNSSEC validation, `trio`, profiling and AppImage. These stay Autotools-only.
- Native Windows builds. `lftp` is POSIX-only.

## Anti-Goals

- Changing the Autotools build's behavior, or editing `configure.ac` or any `Makefile.am`. This keeps upstream merges clean.
- Tests that pass because `assert()` was compiled out. CMake's optimized build types define `NDEBUG`; Autotools does not.

## Approaches

1. **CMake alongside Autotools (chosen).** No disruption to packagers or upstream merges. The cost is two source lists, kept in step by a gate.
2. **CMake replacing Autotools.** One build to maintain, but every platform's gnulib needs must be solved first, and upstream merges become harder.
3. **Meson.** Cleaner syntax and also capable, but the API's likely users are more often on CMake. Meson documents that it has no equivalent to Autotools' generated config headers, so it would not reduce the configuration work.

## Gnulib: What the Test Showed

A throwaway build on 2026-12-19 in `lftp-api-builder:ubuntu-26.04` compiled all of `lftp` against system headers plus a small gnulib subset:

- Autotools compiles 133 gnulib objects. The linked program needs **18**: `argmatch exitfail filemode gettime human localcharset mbswidth md5 memcasecmp modechange parse-datetime passfd quotearg sha1 time_rz xalloc-die xmalloc xstrtoumax`.
- Those 18 compile unmodified from `/usr/share/gnulib/lib`, with `parse-datetime.y` run through `bison`.
- They need a shim header of about 40 lines for declarations that gnulib normally adds to system headers (`timezone_t`, `mbszero`, `c32width`, `streq` and similar).
- The four API test programs, `ftp-mlsd` and `lftp-queue-kill` passed. `ftp-list` and `ftp-cls-l` were skipped, as they are under Autotools.

The test used the `config.h` made by Autotools, and only the static GnuTLS build. Generating `config.h` from CMake, modules, OpenSSL and sanitizers are still unproven.

**Change from the approved outline:** gnulib files are read directly from the installed gnulib package instead of being imported by `gnulib-tool`. This removes the need for `bootstrap`.

## Design

- **Requirements:** CMake 3.28 or later (Ubuntu 26.04 ships 4.2.3), Ninja for the presets, `bison`, `pkg-config`, and gnulib sources at `LFTP_GNULIB_DIR` (default `/usr/share/gnulib`).
- **Options:** `LFTP_WITH_API` (ON), `LFTP_WITH_MODULES` (OFF), `LFTP_TLS` (`gnutls` | `openssl` | `none`, default `gnutls`), `LFTP_ENABLE_IPV6` (ON), `LFTP_ENABLE_NLS` (ON), `LFTP_BUILD_TESTS` (ON).
- **Library names:** unchanged: `liblftp-tasks`, `liblftp-jobs`, `liblftp-api`. Static by default, shared with modules. Protocol and command modules keep their names and load from `<libdir>/lftp/<version>/`.
- **Config header:** CMake generates its own. The shared trailer text is read from the `AH_BOTTOM` block in `configure.ac`, so it exists once.
- **Optimization:** the default build type is `Release`, with `NDEBUG` removed from every build type.
- **Presets:** `static`, `modules`, `noapi`, `asan`, `tidy`.
- **Verification:** a `cmake` gate in `tools/dev/verify.sh` and a CI job. The `tidy` gate moves to CMake's `compile_commands.json`, which removes `bear`.

## Left to the Builder

Helper function names inside the CMake files, probe ordering, and how the comparison scripts parse their inputs.
