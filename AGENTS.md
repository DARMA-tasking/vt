# Working on DARMA/vt

## Project context

vt (virtual transport) is a C++20 runtime for asynchronous many-task programs
built on MPI. Active messages dispatch handlers across ranks. Collection proxies
address migratable objects independently of their current rank. The scheduler
drives progress, epochs track distributed completion, and phases provide
boundaries for load balancing.

- `src/vt/` contains the runtime and public entry point `vt/transport.h`.
  Start in `messaging/`, `scheduler/`, or `termination/` for runtime behavior,
  and `vrt/collection/` for collections and their load balancers (`balance/`).
- `tests/unit/` holds component tests and their shared GoogleTest harness.
  `examples/` shows public API usage. `tests/perf/` holds benchmarks.
- `docs/md/` documents runtime behavior. `cmake/` and `ci/` define build
  options and test configurations.

## Coding guidelines

- Match the surrounding component's conventions, including `.h` declarations,
  `.impl.h` template definitions, and `.cc` implementations where used. Follow
  [style-guidelines.txt](style-guidelines.txt) and [.clang-format](.clang-format)
  for formatting. Use two-space indents, `using` for type aliases, and the
  existing BSD license header and include guard pattern in new C++ files.
- **MPI and progress.** Keep collective calls in the same order on all
  participating ranks. Use VT's scheduler and epoch helpers to wait for VT work
  so communication can keep making progress. Check that deferred work is
  enrolled in the right epoch. [Scheduler guide](docs/md/scheduler.md)
- **Messages and migration.** Keep send buffers alive until the operation
  completes. When a message changes, check its serialization mode. In
  `serialize`, keep the base-class call and include every transmitted field.
  Use collection proxies to address objects that may migrate.
  [Messaging](docs/md/active-messenger.md),
  [collections](docs/md/collection.md)
- **Regression tests.** Use the fixtures in the affected component. Exercise
  cross-rank behavior on at least two ranks and check one-rank behavior when
  the operation supports it. Use the existing `.nompi.cc` convention for tests
  that need no MPI launcher and `.extended.cc` for extended MPI coverage.

## Check changes

From the repository root, use CMake 3.23+, a C++20 compiler, MPI, and zlib.
The [build guide](docs/md/building.md) covers dependency setup, including
DARMA/checkpoint and DARMA/loc, and Docker configurations.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DBUILD_TESTING=ON \
  -Dvt_build_tests=ON -Dvt_build_examples=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure --no-tests=error -L 'unit_test|example'
git diff --check HEAD
```

For a focused check, build the component target and have CTest run its MPI rank
variants. For example, for the active-send suite:

```sh
cmake --build build --target active_basic --parallel
ctest --test-dir build --output-on-failure --no-tests=error \
  -R '^vt:TestActiveSend[.]'
```

Set `-Dvt_tests_num_nodes=2` at configure time to limit local runs to one and two
ranks. When a change touches a build-time feature, verify the affected
configuration. Report which tests and rank counts ran and any blockers.

## Git and pull requests

For issue-linked PRs to `develop`, start the branch name with the issue number,
prefix the PR title and commit subjects with `#<issue>:`, and put
`Fixes #<issue>` in the PR description. CI checks commit signatures, formatting,
and source license headers and include guards.
