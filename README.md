LFTP
====

> [!CAUTION]
> **Not production ready.** This fork is for testing only. Do not use it for real workloads or with data or credentials you care about.

> [!IMPORTANT]
> **This expansion is entirely AI-generated.** Everything this fork adds to the main [lftp](https://github.com/lavv17/lftp) project, including the native API (`liblftp-api`) and the CMake build, was created by AI (Anthropic's Claude and Google's Gemini), steered by human prompting and the [Superpowers](https://github.com/obra/superpowers) skills. It is not part of, or endorsed by, the main project.

> [!WARNING]
> **Work in progress.** Features are incomplete, and the API and build options can change or break at any time.

Command line driven, shell-like, reliable file transfer program. It supports a number of protocols and even BitTorrent with DHT! IPv6 is fully supported too.

To build from GIT sources, run `autogen.sh` script to create Makefiles. You will need autoconf, libtool, gettext-devel, automake, gnulib.
You can get gnulib using `git clone git://git.savannah.gnu.org/gnulib`.

Also for compiling lftp you will need these libraries:
* readline-devel
* zlib-devel
* gnutls-devel or openssl-devel (optional)
* expat-devel (optional)

[![Flattr this git repo](http://api.flattr.com/button/flattr-badge-large.png)](https://flattr.com/submit/auto?user_id=lavv17&url=https://github.com/lavv17/lftp&title=LFTP+-+sophisticated+file+transfer+program&language=en_GB&tags=github&category=software)

## Building with CMake

Autotools (above) remains the reference build. CMake builds, tests and installs `lftp` and `liblftp-api` on Linux with glibc or musl, without `bootstrap`. It needs CMake 3.28 or later, Ninja, `bison`, `pkg-config`, the libraries listed above and the gnulib sources (default `/usr/share/gnulib`, the Debian/Ubuntu `gnulib` package).

```sh
cmake --preset static
cmake --build --preset static
ctest --preset static
```

The presets are `static` (static libraries), `modules` (shared libraries and protocol modules), `noapi` (without `liblftp-api`) and `asan` (clang with AddressSanitizer and UBSan). `static`, `modules` and `noapi` use the compiler named by `CC` and `CXX`. Each builds in `build/<preset>`. A source file added to the tree must be listed in both `Makefile.am` and `src/sources.cmake`.

Options (`cmake --preset static -DOPTION=value`):

| Option | Default | Meaning |
| :--- | :--- | :--- |
| `LFTP_WITH_API` | `ON` | build `liblftp-api` |
| `LFTP_WITH_MODULES` | `OFF` | shared libraries and loadable protocol modules |
| `LFTP_TLS` | `gnutls` | `gnutls`, `openssl` or `none` |
| `LFTP_ENABLE_IPV6` | `ON` | IPv6 code |
| `LFTP_ENABLE_NLS` | `ON` | translations (needs `msgfmt`) |
| `LFTP_BUILD_TESTS` | `ON` | build and register the tests |
| `LFTP_GNULIB_DIR` | `/usr/share/gnulib` | the gnulib sources |

`cmake --install build/static --prefix /opt/lftp` installs what `make install` does, plus a CMake package. A project uses it with `find_package`; the package needs CMake 3.24 or later for the static libraries. The program must define `program_name`, which the lftp libraries expect (`lftp.cc` defines it):

```cmake
cmake_minimum_required(VERSION 3.24)
project(app C CXX)
find_package(lftp CONFIG REQUIRED)
add_executable(app main.c)
target_link_libraries(app PRIVATE lftp::api)
```

```c
#include <stdio.h>
#include "lftp/api.h"

char *program_name;

int main(int argc, char **argv)
{
   lftp_api_ctx_t *ctx;

   program_name = argv[0];
   ctx = lftp_api_ctx_create();
   if(!ctx)
      return 1;
   printf("created a context (%d arguments)\n", argc);
   lftp_api_ctx_destroy(ctx);
   return 0;
}
```

Configure it with `-DCMAKE_PREFIX_PATH=/opt/lftp`. `lftp::api` links `lftp::jobs` and `lftp::tasks`; the project needs C++ enabled (`C CXX`).

### Alpine Linux (musl)

The CMake build also works natively on Alpine. Install the build packages:

```sh
apk add build-base git cmake samurai bison gettext gettext-dev pkgconf linux-headers \
  readline-dev ncurses-dev gnutls-dev expat-dev zlib-dev libidn2-dev
```

Use `openssl-dev` instead of `gnutls-dev` with `-DLFTP_TLS=openssl`.

Alpine has no gnulib package. Copy the directory `/usr/share/gnulib` of Ubuntu 26.04's `gnulib` package to the same place, or point CMake to it with `-DLFTP_GNULIB_DIR=<directory>`. `tools/dev/Dockerfile.alpine` shows how to take it from an Ubuntu image.

```sh
cmake --preset static
cmake --build --preset static
```

The result is linked dynamically: it needs musl and the shared libraries of the packages above (`readline`, `gnutls` and so on) on the computer where it runs.

The tests need `bash`, `perl`, `tzdata` and `util-linux-misc` as well. To build and test in a container: `bash tools/dev/verify-alpine.sh` (the image: see the header of `tools/dev/Dockerfile.alpine`).

musl knows fewer character sets than glibc. lftp refuses a setting such as `fish:charset GBK` there with "this encoding is not supported".
