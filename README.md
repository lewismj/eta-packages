# eta-packages

Native packages for [Eta](https://github.com/lewismj/eta): Eta modules backed
by a C++ sidecar library, each in its own folder and released on its own.

| Package | Folder | Eta module | What it wraps |
|---|---|---|---|
| `eta-duckdb` | [`db/duckdb`](db/duckdb) | `db.duckdb` | [DuckDB](https://duckdb.org), in-process SQL |
| `eta-mongodb` | [`db/mongodb`](db/mongodb) | `db.mongodb` | [MongoDB](https://www.mongodb.com) client, on its C driver |
| `eta-lightgbm` | [`ml/lightgbm`](ml/lightgbm) | `ml.lightgbm` | [LightGBM](https://github.com/microsoft/LightGBM), gradient boosting |
| `eta-highs` | [`numerics/highs`](numerics/highs) | `optim.highs` | [HiGHS](https://highs.dev), linear, whole-number and quadratic optimisation |
| `eta-http` | [`net/http`](net/http) | `net.http` | [libcurl](https://curl.se), an HTTP client |

## What a package is

A package is a folder with an `eta.toml`: its name, version, the Eta versions
it works with, its Eta sources (`src/`), and, for a native package, its
sidecar: a shared library Eta loads to provide the package's primitives.

The sidecar is built per platform and published as a release asset of this
repository. `eta.toml` lists each platform's build in a `[[native.targets]]`
row, with the file's `sha256` and the `url` to download it from. Eta checks
the sha256 before it loads anything.

## Using a package

Add it to your project's `eta.toml`, by tag and folder:

```toml
[dependencies]
eta-duckdb = { git = "https://github.com/lewismj/eta-packages", tag = "duckdb-v0.2.1", subdir = "db/duckdb" }
eta-http   = { git = "https://github.com/lewismj/eta-packages", tag = "http-v0.2.1",   subdir = "net/http" }
```

or `eta add eta-duckdb --git https://github.com/lewismj/eta-packages --tag duckdb-v0.2.1 --subdir db/duckdb`.

`eta build` resolves the tag to a commit and pins it in `eta.lock`, clones the
repository once (packages from it share the clone), downloads each package's
sidecar for your platform and checks its sha256. Later builds use the pinned
commit and the cached download, with no network. `eta update` moves to what
the tags point at now.

A package without a build for your platform fails with, for example,
*"eta-duckdb has no prebuilt sidecar for aarch64-apple-darwin"*.

## Versions

Tags are `<package>-v<version>`, e.g. `duckdb-v0.2.1`; each package is
released on its own.

A sidecar links Eta's runtime and uses its internal headers, so it runs only
on the Eta minor release it was built against. Each `eta.toml` says so
(`[compatibility] eta = ">=0.4.0, <0.5"`), and a new Eta minor release means
new package releases. The Eta version is set once, in
[`cmake/EtaVersion.cmake`](cmake/EtaVersion.cmake).

## Building

The packages build against an installed Eta release and its SDK, the
`eta-sdk-<version>-<platform>` archive of the same release. The SDK has
`eta_core` (static), its headers and `EtaConfig.cmake`. Unpack it where you
unpacked the Eta bundle: it adds `include/` and `lib/` to the same folder,
and the bundle's installer copies them with the rest.

You also need CMake 3.28+, a C++23 compiler, Boost 1.88+ (headers), Python 3
(for the HTTP tests' loopback server) and git. DuckDB, LightGBM, libcurl, HiGHS and the
MongoDB C driver are fetched and built at their pinned versions. On Linux the
driver needs OpenSSL 3 headers (`libssl-dev`).

```powershell
cmake -S . -B build -DCMAKE_PREFIX_PATH=C:/eta -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
ctest --test-dir build -C Release --output-on-failure
```

`C:/eta` is the Eta install. With vcpkg, add
`-DCMAKE_TOOLCHAIN_FILE=<vcpkg>/scripts/buildsystems/vcpkg.cmake`.
`-DETA_PACKAGES_DUCKDB=OFF` (or `_LIGHTGBM`, `_HTTP`, `_MONGODB`, `_HIGHS`) leaves a package out,
and a package also configures on its own: `cmake -S db/duckdb ...`.

Build in Release: the SDK is a Release build, and on Windows Debug and Release
runtimes cannot be mixed.

Each build writes the sidecar into the package's `libs/<arch>/` and records
its sha256 in `eta.toml`, so the package works from the source tree. Built
sidecars are not committed.

### Developing a package with an unreleased Eta

Install your Eta build, SDK included, and point `CMAKE_PREFIX_PATH` at it:

```powershell
cmake --install <eta>/build-release --prefix C:/eta-dev
cmake --install <eta>/build-release --prefix C:/eta-dev --component eta_sdk
cmake -S . -B build-dev -DCMAKE_PREFIX_PATH=C:/eta-dev -DCMAKE_BUILD_TYPE=Release
```

## Releasing a package

```powershell
scripts\release-package.ps1 duckdb 0.2.0 -EtaPrefix C:\eta    # Windows
scripts/release-package.sh  duckdb 0.2.0 /opt/eta             # Linux / WSL
```

On each platform, this sets the version in `eta.toml` (and in every target
`url`), builds and tests the package, records the sidecar's sha256, and copies
the sidecar to `dist/` under the name its `url` gives. Then commit
`eta.toml`, tag `duckdb-v0.2.1`, push the tag, and upload `dist/` to that
tag's GitHub release. The sidecar does not depend on `eta.toml`, so tagging
the commit that records its sha256 is safe.

## Layout

```
db/duckdb/       eta-duckdb: eta.toml, src/ (Eta and C++), tests/, cmake/
db/mongodb/      eta-mongodb, with examples/
ml/lightgbm/     eta-lightgbm, with examples/
net/http/        eta-http, with examples/ (run by its smoke test)
numerics/highs/  eta-highs, with examples/ (run by its smoke test)
docs/            package guides; docs/plan/ for packages being designed
cmake/           EtaVersion.cmake
scripts/         release-package.*
```

## Licence

Apache 2.0, as Eta ([LICENSE.txt](LICENSE.txt)). DuckDB, LightGBM, libcurl,
HiGHS and the MongoDB C driver keep their own licences.
