# Native CMake build cache

Restore before configuring and snapshot after compiling, before changing build
products for distribution. Each project keeps its existing generator and build
configuration. Compile concurrency is bounded to the hosted runners: 3 on macOS,
4 on Linux and 2 on Windows.

The private artifact contains the selected `build/` directories and a manifest
of source hashes and timestamps. Identical checked-out files recover their old
timestamps; changed files become newer than the compiled outputs. Adding or
removing source/header files invalidates compilation, including optional headers.
CMake still configures on every run, so the current version, commit and build
number are generated and verified normally.

The cache identity includes runner image, architecture, Python/CMake versions,
checkout path, configuration, build scripts and pinned submodules. Source edits
reuse unaffected objects. Toolchain or build configuration changes start cold.
Only successful same-repository push/manual runs of this workflow are eligible;
pull requests can read these caches but do not publish them. Artifacts expire
after 14 days and are excluded from release asset downloads. This also permits
reuse between separate release tags, which ordinary GitHub cache scoping limits.
A service/download failure falls back to compilation.

Validate the helper with:

```sh
python .github/actions/native-cache/test_cache.py
python .github/actions/native-cache/test_incremental.py
```

The incremental check compiles a small real CMake project, restores its outputs
as if on a fresh runner, checks that unchanged objects are reused, then verifies
that changed build identity and changed source rebuild the required objects.
