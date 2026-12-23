#!/bin/bash
# The `cmake` verification gate: builds with CMake and compares the result
# with the Autotools build. Run by tools/dev/verify.sh inside the builder
# image, in a bootstrapped copy of the tree. Usage: cmake-gate.sh <jobs>
set -euo pipefail
jobs=$1
die() { echo "error: $*" >&2; exit 1; }

# The tests that skip themselves (exit status 77) in a build with live network
# tests missing. module1 skips only when no module is built.
skips_common="ftp-cls-l ftp-list http-get lftp-https-get"

# build_variant <name> <cmake option>...: configure and build build/<name>
# without a preset (the variants that have none).
build_variant() {
  local name=$1; shift
  cmake -S . -B "build/$name" -G Ninja "$@"
  cmake --build "build/$name" -j "$jobs"
  [ -f "build/$name/src/lftp" ] && [ -x "build/$name/src/lftp" ] \
    || die "build/$name/src/lftp is missing or not executable"
}

# build_preset <name>: configure and build with the preset of that name, in
# build/<name> (CMakePresets.json).
build_preset() {
  local name=$1
  cmake --preset "$name"
  cmake --build --preset "$name" -j "$jobs"
  [ -f "build/$name/src/lftp" ] && [ -x "build/$name/src/lftp" ] \
    || die "build/$name/src/lftp is missing or not executable"
}

# run_tests <name> <total> <skipped test names, sorted>: run ctest with the test
# preset <name> (its environment, such as the sanitizer options, applies only
# through the preset, not through --test-dir) and check the number of tests,
# that none failed, and the exact list of skips.
run_tests() {
  local name=$1 want_total=$2 want_skips=$3 total skips
  [ -x "build/$name/src/lftp" ] || die "build/$name/src/lftp is missing or not executable"
  ctest --preset "$name" -N > "ctest-N-$name.txt" 2>&1 \
    || { cat "ctest-N-$name.txt"; die "$name: 'ctest -N' failed, so the tests cannot be counted"; }
  total=$(sed -n 's/^Total Tests: //p' "ctest-N-$name.txt")
  [ "$total" = "$want_total" ] || die "$name: $total tests, expected $want_total"
  ctest --preset "$name" -j "$jobs" > "ctest-$name.txt" 2>&1 \
    || { cat "ctest-$name.txt"; die "$name: ctest failed"; }
  cat "ctest-$name.txt"
  grep -q "tests passed, 0 tests failed out of $want_total\$" "ctest-$name.txt" \
    || die "$name: ctest did not report 0 failed tests out of $want_total"
  skips=$(sed -n 's/^[[:space:]]*[0-9][0-9]* - \(.*\) (Skipped)$/\1/p' "ctest-$name.txt" | sort | tr '\n' ' ')
  skips=${skips% }
  [ "$skips" = "$want_skips" ] || die "$name: skipped tests are '$skips', expected '$want_skips'"
}

# check_ndebug <build dir> <object>...: a -DNDEBUG in the user's own flags must
# not turn assertions off. On every compile line, -UNDEBUG must follow the last
# -DNDEBUG; no such line is also a failure. Each <object> (relative to the
# build dir) needs a compile line of its own, with the same property.
check_ndebug() {
  local dir=$1 obj flags; shift
  # Link lines carry the user flags too, so only compile (.o) statements count.
  awk '/^build [^ ]+\.o: / { obj = 1; next }
       /^build / { obj = 0 }
       obj && /^ *FLAGS = / && /-DNDEBUG/ { print }' "$dir/build.ninja" > ndebug-flags.txt
  [ -s ndebug-flags.txt ] || die "no compile line in $dir has -DNDEBUG"
  if sed 's/.*-DNDEBUG//' ndebug-flags.txt | grep -qvE -- ' -UNDEBUG( |$)'; then
    die "$dir: -DNDEBUG from user flags is not undone by -UNDEBUG"
  fi
  for obj in "$@"; do
    flags=$(awk -v obj="build $obj:" 'index($0, obj) == 1 { found = 1; next }
      found && /^ *FLAGS = / { print; exit }
      /^build / { found = 0 }' "$dir/build.ninja")
    case "$flags" in
      *-DNDEBUG*-UNDEBUG*) ;;
      *) die "$dir/$obj: no compile line, or -UNDEBUG does not follow -DNDEBUG" ;;
    esac
    case "${flags##*-DNDEBUG}" in
      *-UNDEBUG*) ;;
      *) die "$dir/$obj: -UNDEBUG does not follow the last -DNDEBUG" ;;
    esac
  done
}

# ldd_of <file>: ldd output in $ldd_out; a failing ldd is an error of its own.
ldd_of() {
  ldd_out=$(ldd "$1" 2>&1) || die "ldd failed on $1: $ldd_out"
  case "$ldd_out" in *libc.so*) ;; *) die "ldd printed nothing usable for $1" ;; esac
}

# soname_of <file>: the SONAME of a shared library, empty if it has none.
soname_of() { readelf -d "$1" | sed -n 's/.*(SONAME).*\[\(.*\)\].*/\1/p'; }

# check_shared_names <dir> <module dir>: the shared libraries of the modular
# build, in the build tree (both directories are build/modules/src) or
# installed (the library directory, and <libdir>/lftp/<version>). As in
# Autotools (src/Makefile.am), tasks, jobs and api are libtool 0:0:0
# (lib<n>.so.0.0.0, SONAME lib<n>.so.0, symlinks .so.0 and .so); pty and
# network use -avoid-version (lib<n>.so only, SONAME lib<n>.so).
check_shared_names() {
  local dir=$1 moddir=$2 n f
  for n in tasks jobs api; do
    f="$dir/liblftp-$n.so"
    [ -f "$f.0.0.0" ] && [ ! -L "$f.0.0.0" ] || die "$f.0.0.0 is missing or not a regular file"
    [ "$(readlink "$f.0")" = "liblftp-$n.so.0.0.0" ] || die "$f.0 is not a link to liblftp-$n.so.0.0.0"
    [ "$(readlink "$f")" = "liblftp-$n.so.0" ] || die "$f is not a link to liblftp-$n.so.0"
    [ "$(soname_of "$f.0.0.0")" = "liblftp-$n.so.0" ] \
      || die "$f.0.0.0 has SONAME '$(soname_of "$f.0.0.0")', expected liblftp-$n.so.0"
  done
  for n in pty network; do
    f="$moddir/liblftp-$n.so"
    [ -f "$f" ] && [ ! -L "$f" ] || die "$f is missing or not a regular file"
    [ -z "$(ls "$f".* 2>/dev/null)" ] || die "liblftp-$n has versioned files: $(ls "$f".*)"
    [ "$(soname_of "$f")" = "liblftp-$n.so" ] \
      || die "$f has SONAME '$(soname_of "$f")', expected liblftp-$n.so"
  done
}

# list_install <root>: "mode path" of every installed file and link except
# libtool .la files and CMake package files, sorted by path.
list_install() {
  [ -d "$1" ] || die "$1 does not exist: nothing was installed there"
  (cd "$1" && find . \( -type f -o -type l \) ! -name '*.la' ! -path '*/cmake/*' \
     -printf '%m %p\n' | sort -k2)
}

# elf_files <root>: every ELF file below <root> except static archives.
elf_files() {
  local f
  find "$1" -type f ! -name '*.a' | while IFS= read -r f; do
    if readelf -h "$f" > /dev/null 2>&1; then printf '%s\n' "$f"; fi
  done
}

# rpath_of <file>: the RPATH or RUNPATH entries of an ELF file, one per line.
rpath_of() {
  readelf -d "$1" | sed -n 's/.*(R\(UN\)\{0,1\}PATH).*\[\(.*\)\].*/\2/p' | tr ':' '\n'
}

# check_rpaths <root>: no installed ELF file may point into the build or source
# tree: every RPATH entry must start with $ORIGIN. At least one ELF file must
# have been found, so that an empty scan cannot pass.
check_rpaths() {
  local root=$1 f entry n=0
  while IFS= read -r f; do
    n=$((n + 1))
    while IFS= read -r entry; do
      [ -z "$entry" ] && continue
      case "$entry" in
        '$ORIGIN'|'$ORIGIN/'*) ;;
        *) die "$f has RPATH entry '$entry', which is not relative to \$ORIGIN" ;;
      esac
    done < <(rpath_of "$f")
  done < <(elf_files "$root")
  [ "$n" -gt 0 ] || die "no ELF file found below $root"
}

# need_rpath <file> <entry>...: the file's RPATH must contain every entry.
need_rpath() {
  local f=$1 entry; shift
  for entry in "$@"; do
    rpath_of "$f" | grep -qxF -- "$entry" \
      || die "$f: RPATH '$(rpath_of "$f" | tr '\n' ':')' lacks '$entry'"
  done
}

# check_package_files <prefix>: the exported CMake files must not mention the
# build, source or install directory: the package must work from its prefix
# alone. Returns the directory of lftp-config.cmake in $package_dir.
check_package_files() {
  local prefix=$1
  package_dir=$(dirname "$(find "$prefix" -name lftp-config.cmake)")
  [ -f "$package_dir/lftp-config.cmake" ] || die "no lftp-config.cmake below $prefix"
  [ -f "$package_dir/lftp-config-version.cmake" ] || die "no lftp-config-version.cmake in $package_dir"
  ls "$package_dir"/lftp-targets*.cmake > /dev/null 2>&1 || die "no lftp-targets*.cmake in $package_dir"
  if grep -rnF -e "$PWD" "$package_dir"; then
    die "exported CMake files in $package_dir mention $PWD (build, source or install tree)"
  fi
}

# consume <name> <prefix> [module dir]: build tests/cmake-consumer against the
# package in <prefix> and run it. Only <prefix> is searched; the program must
# find its libraries without LD_LIBRARY_PATH, and every liblftp library it loads
# must come from <prefix>. The consumer opens an ftp session, which a modular
# build loads from the directory compiled into it: that is the prefix the
# build was configured for, not <prefix>, so the modular consumer gets the
# installed module directory as [module dir] (LFTP_MODULE_PATH).
consume() {
  local name=$1 prefix=$2 modenv=()
  if [ -n "${3:-}" ]; then modenv=("LFTP_MODULE_PATH=$3"); fi
  cmake -S tests/cmake-consumer -B "build/consumer-$name" -G Ninja \
    -DCMAKE_PREFIX_PATH="$prefix" -DCMAKE_FIND_USE_PACKAGE_REGISTRY=OFF \
    -DCMAKE_FIND_USE_SYSTEM_PACKAGE_REGISTRY=OFF
  grep -q "^lftp_DIR:PATH=$prefix/.*/cmake/lftp\$" "build/consumer-$name/CMakeCache.txt" \
    || die "consumer-$name did not find lftp in $prefix: $(grep '^lftp_DIR' "build/consumer-$name/CMakeCache.txt")"
  cmake --build "build/consumer-$name"
  env -u LD_LIBRARY_PATH -u LFTP_MODULE_PATH "${modenv[@]}" "build/consumer-$name/consumer" \
    || die "consumer-$name exited with status $?"
  ldd_of "build/consumer-$name/consumer"
  if printf '%s\n' "$ldd_out" | grep 'liblftp' | grep -vF -e "$prefix/"; then
    die "consumer-$name loads a liblftp library from outside $prefix"
  fi
}

rm -f lib/config.h
build_preset static
bash tools/dev/compare-sources.sh
# Assertions must be live: a false one has to abort.
if grep -q -- -DNDEBUG build/static/build.ninja; then die "build/static defines NDEBUG"; fi
run_tests static 22 "$skips_common module1"

# Modules: shared libraries and one module per protocol and command.
build_preset modules
for m in proto-ftp proto-http proto-file proto-fish proto-sftp cmd-mirror cmd-sleep cmd-torrent; do
  [ -f "build/modules/src/$m.so" ] || die "build/modules/src/$m.so was not built"
done
check_shared_names build/modules/src build/modules/src
[ -f build/modules/tests/.libs/module1.so ] || die "build/modules/tests/.libs/module1.so was not built"
if grep -q -- -DNDEBUG build/modules/build.ninja; then die "build/modules defines NDEBUG"; fi
run_tests modules 22 "$skips_common"
ctest --test-dir build/modules -R '^module1$' > ctest-module1.txt 2>&1 || die "module1 failed in build/modules"
grep -q 'Passed' ctest-module1.txt || die "module1 did not pass in build/modules"
# lftp must start and exit cleanly with every module loaded, alone and together.
# (A static-initialisation-order bug shows as an abort at exit.)
export LFTP_MODULE_PATH="$PWD/build/modules/src:$PWD/build/modules/tests/.libs"
all=""
for m in proto-ftp proto-http proto-file proto-fish proto-sftp cmd-mirror cmd-sleep cmd-torrent module1; do
  build/modules/src/lftp -c "module $m; exit" > module-run.txt 2>&1 \
    || { cat module-run.txt; die "lftp exits with an error after loading module $m"; }
  all="$all module $m;"
done
build/modules/src/lftp -c "$all exit" > module-run.txt 2>&1 \
  || { cat module-run.txt; die "lftp exits with an error after loading every module"; }
unset LFTP_MODULE_PATH

# No API: no archive, and 14 tests.
build_preset noapi
test ! -e build/noapi/src/liblftp-api.a || die "build/noapi has liblftp-api.a"
run_tests noapi 14 "$skips_common module1"

# AddressSanitizer and UBSan (clang): the tests run with the preset's
# ASAN_OPTIONS and UBSAN_OPTIONS. The code must really be instrumented: an
# instrumented object refers to the runtime (undefined __asan_ and __ubsan_handle_
# symbols). The linked program always has them, so the objects are checked.
build_preset asan
for o in src/CMakeFiles/lftp.dir/lftp.cc.o tests/CMakeFiles/api-c-abi.dir/api-c-abi.cc.o; do
  nm "build/asan/$o" > nm-asan.txt 2>&1 || { cat nm-asan.txt; die "nm failed on build/asan/$o"; }
  grep -q ' U __asan_' nm-asan.txt || die "build/asan/$o is not compiled with AddressSanitizer"
  grep -q ' U __ubsan_handle_' nm-asan.txt || die "build/asan/$o is not compiled with UBSan"
done
if grep -q -- -DNDEBUG build/asan/build.ninja; then die "build/asan defines NDEBUG"; fi
run_tests asan 22 "$skips_common module1"

# TLS variants: configure and build only.
build_variant openssl -DLFTP_TLS=openssl -DLFTP_BUILD_TESTS=OFF
ldd_of build/openssl/src/lftp
case "$ldd_out" in *libssl*) ;; *) die "build/openssl/src/lftp is not linked with libssl" ;; esac
build_variant notls -DLFTP_TLS=none -DLFTP_BUILD_TESTS=OFF
ldd_of build/notls/src/lftp
case "$ldd_out" in *libssl*|*libgnutls*) die "build/notls/src/lftp is linked with a TLS library" ;; esac

./configure --with-api >/dev/null
bash tools/dev/compare-config.sh lib/config.h build/static/config.h
# What Autotools installs, to compare with CMake's installation below. It needs
# the real lib/config.h, so it comes before the stale header is put there.
make -j "$jobs" > make-auto.log 2>&1 || { tail -30 make-auto.log; die "the Autotools build failed"; }
make install DESTDIR="$PWD/inst-auto" > make-install-auto.log 2>&1 \
  || { tail -30 make-install-auto.log; die "make install failed"; }
# Stale in-tree headers (configure just made lib/config.h) must not be used.
printf '#error stale in-tree header used\n' > lib/config.h
cmake --build build/static --clean-first -j "$jobs"
# A wrong gnulib path must be reported clearly.
if cmake -S . -B build/nognulib -G Ninja -DLFTP_GNULIB_DIR=/nonexistent 2>err.txt; then exit 1; fi
grep -q LFTP_GNULIB_DIR err.txt
# NDEBUG in the user's own flags (static, then modules). The lftp program and
# the test programs need compile lines of their own in build.ninja, not only
# the libraries; so do the module objects and module1.
cmake -S . -B build/ndebug -G Ninja -DCMAKE_C_FLAGS=-DNDEBUG -DCMAKE_CXX_FLAGS=-DNDEBUG
check_ndebug build/ndebug src/CMakeFiles/lftp.dir/lftp.cc.o src/CMakeFiles/lftp.dir/lftp_rl.c.o \
  tests/CMakeFiles/ftp-mlsd.dir/ftp-mlsd.cc.o tests/CMakeFiles/api-policy.dir/api-policy.cc.o \
  tests/CMakeFiles/api-c-abi.dir/api-c-abi.cc.o
cmake -S . -B build/ndebug-modules -G Ninja -DLFTP_WITH_MODULES=ON \
  -DCMAKE_C_FLAGS=-DNDEBUG -DCMAKE_CXX_FLAGS=-DNDEBUG
check_ndebug build/ndebug-modules src/CMakeFiles/lftp.dir/lftp.cc.o \
  src/CMakeFiles/lftp_proto_ftp.dir/ftpclass.cc.o src/CMakeFiles/lftp_cmd_mirror.dir/MirrorJob.cc.o \
  src/CMakeFiles/lftp_network.dir/NetAccess.cc.o src/CMakeFiles/liblftp_api.dir/api/ApiPolicy.cc.o \
  tests/CMakeFiles/module1.dir/module1.cc.o tests/CMakeFiles/api-c-abi.dir/api-c-abi.cc.o

# lftp.conf under a prefix that GNUInstallDirs treats specially: lftp reads the
# SYSCONFDIR it was compiled with, so with prefix /usr the file belongs in /etc.
# Configure only; the install goes to a scratch DESTDIR, never the real /etc.
cmake -S . -B build/usr-prefix -G Ninja -DCMAKE_INSTALL_PREFIX=/usr -DLFTP_BUILD_TESTS=OFF \
  > usr-prefix-configure.log 2>&1 \
  || { tail -30 usr-prefix-configure.log; die "configure with -DCMAKE_INSTALL_PREFIX=/usr failed"; }
sysconf=$(sed -n 's/^#define SYSCONFDIR "\(.*\)"$/\1/p' build/usr-prefix/configmake.h)
[ -n "$sysconf" ] || die "no SYSCONFDIR in build/usr-prefix/configmake.h"
usr_inst="$PWD/usr-prefix-inst"
rm -rf "$usr_inst"
mkdir -p "$usr_inst"
DESTDIR="$usr_inst" cmake --install build/usr-prefix --component config > usr-prefix-install.log 2>&1 \
  || { cat usr-prefix-install.log; die "cmake --install --component config failed for prefix /usr"; }
installed=$(find "$usr_inst" ! -type d)
[ "$installed" = "$usr_inst$sysconf/lftp.conf" ] \
  || die "prefix /usr installed '$installed', expected only $usr_inst$sysconf/lftp.conf (SYSCONFDIR is $sysconf)"
echo '# mine' > "$usr_inst$sysconf/lftp.conf"
DESTDIR="$usr_inst" cmake --install build/usr-prefix --component config > usr-prefix-install.log 2>&1 \
  || { cat usr-prefix-install.log; die "a second install for prefix /usr failed"; }
grep -qx '# mine' "$usr_inst$sysconf/lftp.conf" || die "a reinstall for prefix /usr overwrote the edited $usr_inst$sysconf/lftp.conf"

# ---- Installation ----------------------------------------------------------
# The installed files of the static build must equal what Autotools installs
# (paths and modes; .la files and CMake package files left out).
DESTDIR="$PWD/inst-cmake" cmake --install build/static > install-static.log 2>&1 \
  || { tail -30 install-static.log; die "cmake --install of build/static failed"; }
list_install inst-auto > list-auto.txt
list_install inst-cmake > list-cmake.txt
[ "$(wc -l < list-auto.txt)" -ge 30 ] \
  || die "inst-auto has only $(wc -l < list-auto.txt) files: Autotools installed too little to compare against"
[ -s list-cmake.txt ] || die "cmake --install installed no files (inst-cmake)"
diff -u --label autotools --label cmake list-auto.txt list-cmake.txt \
  || die "the installed files differ ('-' only in Autotools, '+' only in CMake; format: mode path)"
# An edited configuration file survives a reinstall, with DESTDIR and without.
conf=$(sed -n 's/^[0-9]* \.\(.*\/lftp\.conf\)$/\1/p' list-cmake.txt)
[ -n "$conf" ] && [ "$(printf '%s\n' "$conf" | wc -l)" -eq 1 ] \
  || die "expected one lftp.conf in the installed files, found: $conf"
echo '# mine' > "inst-cmake$conf"
DESTDIR="$PWD/inst-cmake" cmake --install build/static > /dev/null
grep -qx '# mine' "inst-cmake$conf" || die "a reinstall with DESTDIR overwrote the edited $conf"
check_rpaths inst-cmake

# Installs under a prefix of their own, and the package used from there alone.
cmake --install build/static --prefix "$PWD/pfx-static" > /dev/null
pconf="$PWD/pfx-static/etc/lftp.conf"
[ -f "$pconf" ] || die "cmake --install did not install $pconf"
echo '# mine' > "$pconf"
cmake --install build/static --prefix "$PWD/pfx-static" > /dev/null
grep -qx '# mine' "$pconf" || die "a reinstall without DESTDIR overwrote the edited $pconf"
cmake --install build/modules --prefix "$PWD/pfx-modules" > /dev/null
check_rpaths pfx-static
check_rpaths pfx-modules
for v in static modules; do
  check_package_files "$PWD/pfx-$v"
done
# The modular build installs relative RPATHs, so it needs neither the prefix it
# was configured for nor its build tree: use it from another prefix with the
# build tree gone.
mv build/modules build/modules.moved
libdir=$(dirname "$(find pfx-modules -name 'liblftp-tasks.so.0.0.0')")
[ -d "$libdir" ] && [ "$(find pfx-modules -name 'liblftp-tasks.so.0.0.0' | wc -l)" -eq 1 ] \
  || die "expected exactly one liblftp-tasks.so.0.0.0 below pfx-modules"
version=$(sed -n 's/^#define VERSION "\(.*\)"$/\1/p' build/modules.moved/config.h)
[ -n "$version" ] || die "no VERSION in build/modules/config.h"
check_shared_names "$libdir" "$libdir/lftp/$version"
for m in proto-ftp proto-http proto-file proto-fish proto-sftp cmd-mirror cmd-sleep cmd-torrent \
         liblftp-pty liblftp-network; do
  [ -f "$libdir/lftp/$version/$m.so" ] || die "module $m.so is not installed in $libdir/lftp/$version"
  need_rpath "$libdir/lftp/$version/$m.so" '$ORIGIN'
done
for m in proto-http cmd-mirror; do
  need_rpath "$libdir/lftp/$version/$m.so" '$ORIGIN/../..'
done
for n in tasks jobs api; do
  need_rpath "$libdir/liblftp-$n.so.0.0.0" '$ORIGIN'
done
# libtool installs shared libraries and modules as 755.
for f in "$libdir"/liblftp-*.so.0.0.0 "$libdir/lftp/$version"/*.so; do
  [ "$(stat -c %a "$f")" = 755 ] || die "$f is installed with mode $(stat -c %a "$f"), Autotools installs 755"
done
need_rpath pfx-modules/bin/lftp '$ORIGIN/../lib'
consume static "$PWD/pfx-static"
consume modules "$PWD/pfx-modules" "$PWD/$libdir/lftp/$version"
mv build/modules.moved build/modules

# An installed modular lftp loads a module with no environment help. It needs
# the prefix it was configured for, so reconfigure build/modules for pfx-mod
# (only the files that read the install directories are rebuilt).
cmake -S . -B build/modules -DCMAKE_INSTALL_PREFIX="$PWD/pfx-mod" > /dev/null
cmake --build build/modules -j "$jobs" > /dev/null
cmake --install build/modules > /dev/null
check_rpaths pfx-mod
mv build/modules build/modules.moved
# Each module is loaded alone first. CMD(module) prints its error but leaves the
# exit status to the next command, so a later command could hide a failure:
# a failure is an exit status other than 0, or any output.
for m in proto-ftp proto-http proto-file proto-fish proto-sftp cmd-mirror cmd-sleep cmd-torrent; do
  env -u LFTP_MODULE_PATH -u LD_LIBRARY_PATH pfx-mod/bin/lftp -c "module $m; exit" \
    > installed-lftp.txt 2>&1 \
    || { cat installed-lftp.txt; die "the installed modular lftp failed to load module $m"; }
  if [ -s installed-lftp.txt ]; then
    cat installed-lftp.txt
    die "the installed modular lftp printed output when loading module $m"
  fi
done
env -u LFTP_MODULE_PATH -u LD_LIBRARY_PATH pfx-mod/bin/lftp -c 'module proto-http; open file:///; ls' \
  > installed-lftp.txt 2>&1 || { cat installed-lftp.txt; die "the installed modular lftp failed to load proto-http"; }
mv build/modules.moved build/modules
