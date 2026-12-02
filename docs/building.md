# Building Kestrel

Requires CMake 3.25+ and GCC 12+/Clang 16+ (`std::expected`). The `Decimal`
implementation uses `__int128`, so MSVC is not supported yet.

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure     # or ./build/kestrel_tests
```

See [testing.md](testing.md) for the database tests, which need a PostgreSQL
database, and for running the whole suite in Docker.

## Dependencies

See `cmake/KestrelDependencies.cmake`. Three must be installed, since they are
found with `find_package(... REQUIRED)` and never fetched:

- OpenSSL
- PostgreSQL's libpq (Debian/Ubuntu: `libpq-dev`; see [database.md](database.md))
- ZLIB (needed by IXWebSocket)

The rest are found with `find_package` if installed and fetched with
FetchContent otherwise: cpr (system libcurl preferred via
`CPR_USE_SYSTEM_CURL`), IXWebSocket (TLS via OpenSSL), nlohmann/json, toml++,
spdlog, CLI11 (for `kestrel_app`) and GoogleTest (only with tests on). The
first configure needs network access if any of these are missing. The cpr
FetchContent fallback is written but has not been exercised here (the system
cpr was found); see [#52](https://github.com/trprice/kestrel/issues/52).

## Targets and options

Targets: `kestrel` (library), `kestrel_app`, `kestrel_tests`.
Options: `-DKESTREL_BUILD_APP=OFF`, `-DKESTREL_BUILD_TESTS=OFF`, and
`-DKESTREL_WERROR=ON` to make warnings errors. All three targets build with
`-Wall -Wextra -Wpedantic` and none warns; CI builds with `KESTREL_WERROR`
on, so a new warning fails it.

## Sanitizers

`-DKESTREL_SANITIZE=` builds everything, the fetched dependencies included,
with AddressSanitizer, UndefinedBehaviorSanitizer or ThreadSanitizer. Use a
separate build directory for each; `build-*/` is git-ignored.

```sh
cmake -S . -B build-asan -DKESTREL_SANITIZE=address,undefined
cmake --build build-asan -j
ctest --test-dir build-asan --output-on-failure

cmake -S . -B build-tsan -DKESTREL_SANITIZE=thread
cmake --build build-tsan -j
ctest --test-dir build-tsan --output-on-failure
```

Allowed values are `address`, `undefined`, `address,undefined` (or
`undefined,address`) and `thread` (thread cannot be combined with address). An undefined-behavior finding aborts
the test instead of printing and carrying on. A sanitized build is several
times slower to compile and run, and the first configure fetches any
dependency that is not installed. TSan is the one to run after touching the
runner, a venue, a stream or `QuoteWriter`, since they are multithreaded.

CI runs both on every push (the `sanitizers` jobs in
`.github/workflows/ci.yml`): `docker/entrypoint.sh` builds with
`KESTREL_SANITIZE` when it is set, e.g.
`docker run --rm -e KESTREL_SANITIZE=thread kestrel-test`. On a host whose
kernel uses 32 bits of mmap randomization (GitHub's runners), TSan needs
`sudo sysctl -w vm.mmap_rnd_bits=28` first.

## clang-tidy

`.clang-tidy` holds the checks: the bug-finding families (bugprone,
performance, concurrency, the static analyzer, the C++ Core Guidelines) minus
the ones that were only noise here; the file says which and why. It reads the
compile database every build writes (`build/compile_commands.json`):

```sh
scripts/ci_clang_tidy.sh -p build                                # changed TUs
run-clang-tidy -p build -quiet '^.*/kestrel/(src|app|tests)/'   # everything
clang-tidy -p build src/data/schwab_streamer.cpp                 # one file
```

The whole tree takes about 12 minutes on 4 cores; CI invokes
`scripts/ci_clang_tidy.sh` (`--docker kestrel-test`) on changed C++ translation
units (`.github/workflows/ci.yml`). It fails only on diagnostics on lines
changed since the base, so warnings in older code (about 70 in the files a
wide change touches) do not block a change; it lists them as ignored, along
with clang's consteval error inside the system spdlog/fmt headers.
