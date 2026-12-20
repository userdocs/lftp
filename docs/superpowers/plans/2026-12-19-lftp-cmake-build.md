# CMake Build (Milestone 2b) Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Start condition:** Milestone 2 is complete. Its Tasks 3 and 4 add source files, so take file lists from `src/Makefile.am` and `tests/Makefile.am` as they are when you start, not from this plan.

**Goal:** Build, test and install `lftp` and `liblftp-api` with CMake on Linux, next to the unchanged Autotools build: glibc first (Tasks 1-5), then native Alpine/musl hosts (Task 6).

**Architecture:** CMake compiles 18 gnulib files straight from the installed gnulib package against system headers plus a shim header. Object libraries are merged into the same `liblftp-*` libraries Autotools makes. Two comparison scripts keep the source lists and configuration macros in step.

**Tech Stack:** CMake >= 3.28, Ninja, CTest, bison, pkg-config, gnulib, Docker images `lftp-api-builder:ubuntu-26.04` and, for Task 6, `lftp-api-builder:alpine-3.25`.

**Spec:** `docs/superpowers/specs/2026-12-19-lftp-cmake-build-design.md`

## Global Constraints

- Do not edit `configure.ac` or any `Makefile.am`.
- `cmake_minimum_required(VERSION 3.28)`. Do not set `CMAKE_CXX_STANDARD`; Autotools uses the compiler default.
- Compile all C++ with `-fno-exceptions -fno-rtti`. `src/api/*` and `tests/api-*.cc` also get `-Wall -Wextra -Werror=format-security -Werror=implicit-fallthrough -Wshadow`.
- No build type may define `NDEBUG`.
- `bootstrap` must not be needed. Never put the repository's `lib/` directory on an include path: after a bootstrap it holds gnulib's replacement system headers.
- The gates run with `--network=none`: no `FetchContent` or downloads.
- LF line endings. GPLv3+ header on new `.h` and `.c`/`.cc` files.
- Before every commit, in PowerShell: `. $PROFILE; gh-swap userdocs`, then check `user.name` and `user.email` as `AGENTS.md` section 2 requires. Each commit also ticks this plan's boxes and updates `docs/superpowers/STATUS.md`.

## Review Focus

1. **Asserts compiled out:** CMake's `Release` adds `-DNDEBUG`, which would turn about 735 test assertions into nothing. `ctest` must fail when an assertion is false. *(Task 2)*
2. **Stale bootstrap output in the checkout:** a developer who has run `bootstrap` and `configure` in-tree has `lib/config.h`, `lib/stdio.h` and others. CMake must ignore them. *(Task 1)*
3. **Existing `lftp.conf`:** `cmake --install` must not overwrite a config file the user has edited. *(Task 4)*
4. **Installed modules not found:** an installed modular `lftp` must load `proto-*.so`, and each module must find `liblftp-network.so`, without environment variables. *(Task 4)*
5. **gnulib missing or a different version:** configure must stop with a message naming the missing file and `LFTP_GNULIB_DIR`, not fail later in the compiler. *(Task 1)*
6. **glibc build changed by musl support:** Task 6 must not add gnulib files or change macros on Ubuntu. `compare-config.sh` and the full gate run must still pass. *(Task 6)*

## File Structure

- `CMakeLists.txt`: project, options, platform check, flags, subdirectories.
- `CMakePresets.json`: `static`, `modules`, `noapi`, `asan`, `tidy`.
- `cmake/LftpVersion.cmake`: version string.
- `cmake/LftpConfig.cmake`, `cmake/config.h.in`, `cmake/configmake.h.in`: probes and generated headers.
- `cmake/LftpGnulib.cmake`, `cmake/gnulib-compat.h`: the gnulib subset and its shims.
- `cmake/lftp-config.cmake.in`: package file for `find_package`.
- `src/sources.cmake`, `src/CMakeLists.txt`: source lists and targets.
- `tests/CMakeLists.txt`, `tests/cmake-consumer/`: tests and the external-project check.
- `po/CMakeLists.txt`: translations.
- `tools/dev/cmake-gate.sh`: everything the `cmake` gate runs.
- `tools/dev/compare-config.sh`, `tools/dev/compare-sources.sh`: drift checks.
- `tools/dev/Dockerfile.alpine`, `tools/dev/verify-alpine.sh`, `tools/dev/alpine-gate.sh`: the Alpine builder and gate.

---

### Task 1: Configuration Header and gnulib Subset

**Files:**
- Create: `CMakeLists.txt`, `cmake/LftpVersion.cmake`, `cmake/LftpConfig.cmake`, `cmake/config.h.in`, `cmake/configmake.h.in`, `cmake/LftpGnulib.cmake`, `cmake/gnulib-compat.h`, `tools/dev/cmake-gate.sh`, `tools/dev/compare-config.sh`
- Modify: `tools/dev/verify.sh`, `tools/dev/Dockerfile`, `.gitignore`

**Interfaces:**
- Produces: cache options from the spec; variable `LFTP_VERSION` (string); interface target `lftp_config` (include paths, `HAVE_CONFIG_H`, forced include of `gnulib-compat.h`, common compile flags); object target `lftp_gnulib`; `compare-config.sh <autotools config.h> <cmake config.h>` (exit 0 when equal, 1 with a diff).

- [x] **Step 1: Add the tools.** Add `cmake ninja-build` to `tools/dev/Dockerfile` and `/build/` to `.gitignore`. Rebuild the image with the command in `AGENTS.md` section 3.

- [x] **Step 2: Add the failing gate.** In `verify.sh`, add `cmake` to `ALL` with a CPU share of 2 and the command `bash tools/dev/cmake-gate.sh $jobs`. The gate script uses `set -euo pipefail`. Write negative checks as `if cmd; then exit 1; fi`, because `set -e` ignores a failing `! cmd`. It begins with:

```bash
jobs=$1
rm -f lib/config.h
cmake -S . -B build/static -G Ninja
cmake --build build/static -j "$jobs"
./configure --with-api >/dev/null
bash tools/dev/compare-config.sh lib/config.h build/static/config.h
# Stale in-tree headers (configure just made lib/config.h) must not be used.
printf '#error stale in-tree header used\n' > lib/config.h
cmake --build build/static --clean-first -j "$jobs"
# A wrong gnulib path must be reported clearly.
if cmake -S . -B build/nognulib -G Ninja -DLFTP_GNULIB_DIR=/nonexistent 2>err.txt; then exit 1; fi
grep -q LFTP_GNULIB_DIR err.txt
```

Run: `bash tools/dev/verify.sh cmake`
Expected: `FAIL cmake`, because there is no `CMakeLists.txt`.

- [x] **Step 3: Write `CMakeLists.txt` and `LftpVersion.cmake`.** Project `lftp`, languages C and CXX. Stop with `FATAL_ERROR` unless the system is Linux with glibc (`__GLIBC__`). Version order: `.tarball-version` file; then `git describe --tags --match "v[0-9]*"` with the leading `v` removed and the first `-` changed to `.`; then `UNKNOWN`. Default `CMAKE_BUILD_TYPE` to `Release` for single-config generators. Remove `-DNDEBUG` from `CMAKE_<C|CXX>_FLAGS_<RELEASE|RELWITHDEBINFO|MINSIZEREL>`. Common C++ warnings: `-Wall -Wwrite-strings -Woverloaded-virtual`.

- [x] **Step 4: Write `LftpConfig.cmake` and `config.h.in`.** Probe every macro that `src/` or the 18 gnulib files refer to and that Autotools defines (about 120; `compare-config.sh` reports what is missing). Fixed requirements:
  - `_GNU_SOURCE` and `_FILE_OFFSET_BITS 64` at the top.
  - `DEFAULT_PAGER "exec more"`, `PACKAGE "lftp"`, `VERSION` from `LFTP_VERSION`.
  - `LFTP_TLS` sets `USE_GNUTLS` or `USE_OPENSSL`. `LFTP_LIBGNUTLS_VERSION_CODE` is `0xMMmmpp` in hex.
  - Libraries: GnuTLS or OpenSSL, zlib, expat, readline and tinfo are found with `find_package` or `pkg_check_modules`; `libidn2` with `pkg_check_modules(... IMPORTED_TARGET)`. Readline and zlib are required; expat and libidn2 are optional.
  - Read the text of the `AH_BOTTOM([ ... ])` block from `configure.ac` at configure time and append it. Stop with `FATAL_ERROR` if the block is not found. Add `configure.ac` to `CMAKE_CONFIGURE_DEPENDS`.
  - `configmake.h` defines `LOCALEDIR`, `PKGLIBDIR`, `PKGDATADIR` and `SYSCONFDIR` from the `GNUInstallDirs` full paths.

- [x] **Step 5: Write `LftpGnulib.cmake` and `gnulib-compat.h`.** Compile these from `${LFTP_GNULIB_DIR}/lib`, with `-DIN_LIBGNU`, position-independent, and warnings off: `argmatch exitfail filemode gettime human localcharset mbswidth md5 memcasecmp modechange passfd quotearg sha1 time_rz xalloc-die xmalloc xstrtoumax`, plus `parse-datetime.y` through `bison`. Copy only the needed headers into the build tree and include that directory; gnulib's own `lib/` contains a `regex.h` that would hide the system one. Check that every listed file exists and name any missing file and `LFTP_GNULIB_DIR` in the `FATAL_ERROR`.

  The shim is force-included after `config.h` and must declare exactly what system headers lack:

| For | Content |
| :--- | :--- |
| all files | `S_IRWXUGO`; `S_ISCTG S_ISDOOR S_ISMPB S_ISMPC S_ISMPX S_ISNWK S_ISPORT S_ISWHT S_ISOFD S_ISOFL S_TYPEISTMO` as 0; `typedef struct tm_zone *timezone_t;` |
| `IN_LIBGNU` only | `streq`, `memeq`, `mbszero` as static inline; `c32width`, `c32isprint`, `c32iscntrl` mapped to `wcwidth`, `iswprint`, `iswcntrl`; prototypes of `tzalloc`, `tzfree`, `localtime_rz`, `mktime_z`; `#include "setlocale_null.h"` |

- [x] **Step 6: Write `compare-config.sh`.** Expand each header with `gcc -E -dM -x c`, keep macros whose names appear in `src/` or the 18 gnulib files, and diff them. Ignore only `VERSION`, `bool`, `true`, `false`, `restrict`, names starting `GNULIB_` or `_GL_`, and `HAVE_COMPOUND_LITERALS`. Any other ignored name needs a comment in the script giving the reason.

- [x] **Step 7: Run the gate.**

Run: `bash tools/dev/verify.sh cmake`
Expected: `PASS cmake`.

- [x] **Step 8: Commit:** `build(cmake): add configuration header and gnulib subset`

---

### Task 2: Static Build and Tests

**Files:**
- Create: `src/sources.cmake`, `src/CMakeLists.txt`, `tests/CMakeLists.txt`, `tools/dev/compare-sources.sh`
- Modify: `CMakeLists.txt`, `tools/dev/cmake-gate.sh`

**Interfaces:**
- Consumes: `lftp_config`, `lftp_gnulib`.
- Produces: targets `liblftp_tasks`, `liblftp_jobs`, `liblftp_api` (output names `lftp-tasks`, `lftp-jobs`, `lftp-api`), `lftp`; list variables in `src/sources.cmake` with the Makefile.am names, for example `liblftp_tasks_la_SOURCES` and `proto_ftp_la_SOURCES`.

- [x] **Step 1: Extend the gate (failing).** After the first build step add:

```bash
bash tools/dev/compare-sources.sh
(cd build/static && ctest --output-on-failure -j "$jobs")
# Assertions must be live: a false one has to abort.
if grep -q -- -DNDEBUG build/static/build.ninja; then exit 1; fi
test "$(ctest --test-dir build/static -N | sed -n 's/^Total Tests: //p')" -ge 11
```

Run: `bash tools/dev/verify.sh cmake`
Expected: `FAIL cmake` at `compare-sources.sh`.

- [x] **Step 2: Write `src/sources.cmake` and `compare-sources.sh`.** The script compares each `*_SOURCES` variable in `src/Makefile.am` with the same-named variable in `sources.cmake`, as sorted sets, and compares test programs in `tests/Makefile.am` with those in `tests/CMakeLists.txt`. It handles backslash continuations and exits 1 naming the variable and the file that differs.

- [x] **Step 3: Write the static targets.** Each protocol and command module is an `OBJECT` library. As in Autotools, `liblftp_tasks` contains pty, network, `proto-*` and gnulib objects, and `liblftp_jobs` contains `cmd-*`. Add them as `$<TARGET_OBJECTS:...>` sources, not linked targets, so they don't appear in the exported package. `lftp` sets `ENABLE_EXPORTS ON`, outputs to `build/<preset>/src/lftp`, and is the only target that links readline.

- [x] **Step 4: Write the tests.** Register every program and script listed in `tests/Makefile.am`. Test programs go in `build/<preset>/tests`, which is also the working directory, because the scripts run `../src/lftp`. Set `SKIP_RETURN_CODE 77`.

- [x] **Step 5: Run the gate.**

Run: `bash tools/dev/verify.sh cmake`
Expected: `PASS cmake`. The log shows 0 failed, with only `ftp-list`, `ftp-cls-l`, `http-get`, `lftp-https-get` and `module1` skipped.

- [x] **Step 6: Prove that drift is caught.** Delete `GetJob.cc` from `sources.cmake`, run `compare-sources.sh`, and check that it exits 1 naming `liblftp_jobs_la_SOURCES` and `GetJob.cc`. Restore it.

- [x] **Step 7: Commit:** `build(cmake): build and test static lftp and liblftp-api`

---

### Task 3: Modules, No-API and TLS Variants

**Files:**
- Modify: `CMakeLists.txt`, `src/CMakeLists.txt`, `tests/CMakeLists.txt`, `tools/dev/cmake-gate.sh`

**Interfaces:**
- Consumes: the targets and source lists from Task 2.
- Produces: with `LFTP_WITH_MODULES`, `MODULE` targets `proto-ftp proto-http proto-file proto-fish proto-sftp cmd-mirror cmd-sleep cmd-torrent` and shared targets `liblftp-pty`, `liblftp-network`.

- [ ] **Step 1: Extend the gate (failing).** Configure, build and run `ctest` in `build/modules` (`-DLFTP_WITH_MODULES=ON`) and `build/noapi` (`-DLFTP_WITH_API=OFF`). Configure and build only in `build/openssl` (`-DLFTP_TLS=openssl`) and `build/notls` (`-DLFTP_TLS=none`). Run the builds one after another with all of the gate's jobs. Add:

```bash
test -f build/modules/src/proto-ftp.so
ctest --test-dir build/modules -R '^module1$' | grep -q 'Passed'
test ! -e build/noapi/src/liblftp-api.a
ldd build/openssl/src/lftp | grep -q libssl
if ldd build/notls/src/lftp | grep -qE 'libssl|libgnutls'; then exit 1; fi
```

Expected: `FAIL cmake` at `proto-ftp.so`.

- [ ] **Step 2: Implement modules.** Define `WITH_MODULES`. Make `liblftp-tasks`, `-jobs` and `-api` shared with `VERSION 0.0.0` and `SOVERSION 0`, matching libtool. Modules have no `lib` prefix. gnulib objects go into `liblftp-tasks` whole, so every module can use them. Link dependencies follow the `*_la_LIBADD` lines in `src/Makefile.am`.

- [ ] **Step 3: Implement the test setup.** Build `module1.so` in `build/<preset>/tests/.libs`, where the script looks for it. Set `LFTP_MODULE_PATH` to `<build>/src:<build>/tests/.libs` for all tests. Build the API targets and `api-*` tests only with `LFTP_WITH_API`.

- [ ] **Step 4: Run the gate.** Expected: `PASS cmake`.

- [ ] **Step 5: Commit:** `build(cmake): support modules, no-API and TLS variants`

---

### Task 4: Installation and `find_package` Support

**Files:**
- Create: `cmake/lftp-config.cmake.in`, `po/CMakeLists.txt`, `tests/cmake-consumer/CMakeLists.txt`, `tests/cmake-consumer/main.c`
- Modify: `CMakeLists.txt`, `src/CMakeLists.txt`, `tools/dev/cmake-gate.sh`

**Interfaces:**
- Consumes: `liblftp_api` and its dependencies.
- Produces: exported targets `lftp::api`, `lftp::jobs`, `lftp::tasks`.

- [ ] **Step 1: Write the consumer.** `project(consumer C CXX)`, `find_package(lftp CONFIG REQUIRED)`, link `lftp::api`. `main.c` creates and frees an API context using the calls at the start of `tests/api-c-abi.cc`, and returns 0 on success. C++ is enabled because the static libraries need its runtime.

- [ ] **Step 2: Extend the gate (failing).** Install both builds and compare with Autotools:

```bash
make -j "$jobs" >/dev/null && make install DESTDIR="$PWD/inst-auto" >/dev/null
DESTDIR="$PWD/inst-cmake" cmake --install build/static
list() { (cd "$1" && find . \( -type f -o -type l \) ! -name '*.la' ! -path '*/cmake/*' | sort); }
diff <(list inst-auto) <(list inst-cmake)
# An edited configuration file survives a reinstall.
echo '# mine' > inst-cmake/usr/local/etc/lftp.conf
DESTDIR="$PWD/inst-cmake" cmake --install build/static
grep -qx '# mine' inst-cmake/usr/local/etc/lftp.conf
for v in static modules; do
  cmake --install "build/$v" --prefix "$PWD/pfx-$v"
  cmake -S tests/cmake-consumer -B "build/consumer-$v" -G Ninja -DCMAKE_PREFIX_PATH="$PWD/pfx-$v"
  cmake --build "build/consumer-$v"
  "build/consumer-$v/consumer"
done
# Installed modules load with no environment help.
cmake -S . -B build/modinst -G Ninja -DLFTP_WITH_MODULES=ON -DLFTP_BUILD_TESTS=OFF -DCMAKE_INSTALL_PREFIX="$PWD/pfx-mod"
cmake --build build/modinst -j "$jobs" && cmake --install build/modinst
env -u LFTP_MODULE_PATH -u LD_LIBRARY_PATH pfx-mod/bin/lftp -c 'module proto-http; open file:///; ls' >/dev/null
```

Restore the real `lib/config.h` (Task 1 replaced it with `#error`) by saving it before that step. Expected: `FAIL cmake` at `diff`.

- [ ] **Step 3: Implement the install rules.** Match the installed files of the Autotools build: scripts, man pages, desktop file, icon, zsh completion, `include/lftp/api.h`. Use `GNUInstallDirs`. Install `lftp.conf` only if it does not exist under `$ENV{DESTDIR}`. Set the install RPATH to the full library directory for programs and libraries, and to `$ORIGIN` plus that directory for files in `<libdir>/lftp/<version>/`.

- [ ] **Step 4: Implement translations.** With `LFTP_ENABLE_NLS`, compile each `po/*.po` with `msgfmt` and install it as `<localedir>/<lang>/LC_MESSAGES/lftp.mo`.

- [ ] **Step 5: Implement the package.** Install the export set, `lftp-config.cmake` and a version file to `<libdir>/cmake/lftp`. Use the leading numeric part of `LFTP_VERSION` as the version, or `0.0.0`. The config file calls `find_dependency` for each library the static build linked, and recreates the `libidn2` pkg-config target.

- [ ] **Step 6: Run the gate.** Expected: `PASS cmake`.

- [ ] **Step 7: Commit:** `build(cmake): install lftp and export lftp::api`

---

### Task 5: Presets, CI and Documentation

**Files:**
- Create: `CMakePresets.json`
- Modify: `tools/dev/verify.sh`, `tools/dev/cmake-gate.sh`, `tools/dev/Dockerfile`, `.github/workflows/ci.yml`, `README.md`, `AGENTS.md`, `.agents/skills/lftp-dev-workflow/SKILL.md`, `docs/superpowers/STATUS.md`

**Interfaces:**
- Consumes: all options and targets above.
- Produces: configure, build and test presets named `static`, `modules`, `noapi`, `asan`; configure and build preset `tidy`.

- [ ] **Step 1: Write the presets.** Ninja, `binaryDir` `${sourceDir}/build/${presetName}`. `asan` uses clang, `-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer`, build type `None`, and the `ASAN_OPTIONS` and `UBSAN_OPTIONS` values from `verify.sh`. `tidy` uses clang and `CMAKE_EXPORT_COMPILE_COMMANDS`. Test presets show output on failure.

- [ ] **Step 2: Use them in the gates.** Switch the `static`, `modules` and `noapi` builds in `cmake-gate.sh` to presets and add `asan`. Change the `tidy` gate to `cmake --preset tidy`, `cmake --build --preset tidy` and `clang-tidy -p build/tidy` with the same checks. Remove `bear` from the Dockerfile and CI, and rebuild the image.

- [ ] **Step 3: Prove that `tidy` still catches problems.** Temporarily add `char b[2]; strcpy(b, "too long");` to a function in `src/api/ApiStatus.cc`. `bash tools/dev/verify.sh tidy` must report `FAIL tidy`. Remove it.

- [ ] **Step 4: Update CI.** Add a `cmake` job for gcc and clang that does **not** run `bootstrap`: configure, build and test the `static` and `modules` presets, plus `asan` once with clang. Change the clang-tidy job as in Step 2. Keep the pinned action versions already in the file.

- [ ] **Step 5: Update the documentation.** `README.md`: the three preset commands, the options from the spec, a `find_package(lftp)` example, and that Autotools remains the reference build. `AGENTS.md` section 3 and the workflow skill: the `cmake` gate, and that a new source file must be added to both `Makefile.am` and `sources.cmake`.

- [ ] **Step 6: Run every gate.**

Run: `bash tools/dev/verify.sh`
Expected: `PASS` for `c99 static modules noapi asan tidy cmake`.

- [ ] **Step 7: Commit:** `build(cmake): add presets, CI and documentation`

---

### Task 6: Native Alpine (musl) Builds

Starts only when Tasks 1-5 are complete, and does not block Milestone 3: if it runs into trouble, record the findings in `STATUS.md` and continue with the API. A fully static binary is **not** part of this task.

**Files:**
- Create: `tools/dev/Dockerfile.alpine`, `tools/dev/verify-alpine.sh`, `tools/dev/alpine-gate.sh`
- Modify: `CMakeLists.txt`, `cmake/LftpConfig.cmake`, `cmake/LftpGnulib.cmake`, `cmake/gnulib-compat.h`, `.github/workflows/ci.yml`, `README.md`, `AGENTS.md`, `docs/superpowers/STATUS.md`; `tests/` only where a test assumes glibc or GNU tools

**Interfaces:**
- Consumes: the `static` and `modules` presets from Task 5 and `tests/cmake-consumer` from Task 4.
- Produces: image `lftp-api-builder:alpine-3.25`; `bash tools/dev/verify-alpine.sh` (prints `PASS alpine` or `FAIL alpine`, log in `.superpowers/verify/alpine.log`).

- [ ] **Step 1: Make the image.** `FROM alpine:3.25` with `build-base bash git cmake bison gettext gettext-dev pkgconf linux-headers readline-dev ncurses-dev gnutls-dev openssl-dev expat-dev zlib-dev libidn2-dev tzdata`, and `samurai` or `ninja-build`, whichever puts `ninja` on `PATH`. Alpine has no gnulib package: fetch a pinned gnulib commit in the Dockerfile to `/usr/share/gnulib`. Choose the commit that Ubuntu 26.04's `gnulib` package was made from, so both platforms compile the same files.

- [ ] **Step 2: Write the failing gate.** `verify-alpine.sh` runs the image with `--network=none`, copies the tracked and untracked non-ignored files as `verify.sh` does, and runs `alpine-gate.sh`. It does not run `bootstrap`. The gate uses `set -euo pipefail` and contains:

```bash
for p in static modules; do
  cmake --preset "$p"
  cmake --build --preset "$p" -j "$jobs"
  ctest --preset "$p" -j "$jobs"
  # Really musl, not a glibc compatibility layer.
  readelf -l "build/$p/src/lftp" | grep -q 'ld-musl'
done
cmake --install build/static --prefix "$PWD/pfx"
cmake -S tests/cmake-consumer -B build/consumer -G Ninja -DCMAKE_PREFIX_PATH="$PWD/pfx"
cmake --build build/consumer
build/consumer/consumer
```

Run: `bash tools/dev/verify-alpine.sh`
Expected: `FAIL alpine` with "supports Linux with glibc only".

- [ ] **Step 3: Accept musl.** musl defines no identifying macro. When `__GLIBC__` is missing, accept the system only if `${CMAKE_C_COMPILER} -dumpmachine` contains `musl`; otherwise stop with an error naming glibc and musl as the supported C libraries.

- [ ] **Step 4: Fix configuration and gnulib.** Let probes decide; do not add a "musl" branch where a feature test works. Check these first: whether `gettext()` needs `-lintl` (use `find_package(Intl)`), what `setlocale_null.h` needs, the `iconv`, `openpty` and `res_search` probes, and the file-type macros in `gnulib-compat.h`. If musl needs an additional gnulib file, compile it only when its probe fails, so the glibc build stays at 18 files. The message for a missing gnulib must also say how to get it on Alpine.

- [ ] **Step 5: Make the tests pass.** Fix assumptions about GNU tools or glibc in the tests themselves. Do not skip a test that runs on Ubuntu without giving the reason in the task report. Core `src/` changes must be small and correct on both C libraries.

- [ ] **Step 6: Run both platforms.**

Run: `bash tools/dev/verify-alpine.sh`, then `bash tools/dev/verify.sh`
Expected: `PASS alpine`, and `PASS` for `c99 static modules noapi asan tidy cmake`.

- [ ] **Step 7: CI and documentation.** Add an `alpine` job that builds `Dockerfile.alpine` and runs the gate. `README.md`: the Alpine packages, how to get the pinned gnulib commit, and that the result is linked dynamically. `AGENTS.md` section 3: the Alpine gate.

- [ ] **Step 8: Commit:** `build(cmake): support native Alpine (musl) builds`
