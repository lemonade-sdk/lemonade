# TheNoise Backend Options

[TheNoise](https://github.com/lemonade-sdk/thenoise) is Lemonade's PyTorch engine for images, video and 3D models. Its command-line options are listed in the [CLI guide](../cli.md#thenoise-thenoise-recipe). This page covers how `thenoise:rocm` is installed.

`lemonade backends install` sets up each backend one way per platform:

| Backend | Linux | Windows |
|---|---|---|
| `thenoise:rocm` | A locked Python environment that [uv](https://github.com/astral-sh/uv) installs from pinned wheels | TheNoise's release bundle |
| `thenoise:cuda` | TheNoise's release bundle | TheNoise's release bundle |

## The locked environment

The environment holds the same Python packages as TheNoise's own ROCm build for that GPU family: its Torch, ROCm and comfy-kitchen versions come from TheNoise's build script, and every wheel is pinned by URL, SHA-256 and size. TheNoise starts with the variables its own launcher sets. The install works as [for `sglang:rocm`](sglang.md#install), and the new environment becomes active only after a check on the GPU. No C compiler or system ROCm is needed.

It needs Linux x86_64 and the glibc version the wheels were built for. After a Lemonade update that pins a new TheNoise, the next install or model load downloads it, so be online once.

A release bundle that an older Lemonade installed is removed when the environment is installed.

To run your own TheNoise build, set `thenoise.rocm_bin` to the path of its `bin` directory. A release tag or `latest` works on Windows only.

### What it shares with other backends

An environment hard-links its files from the wheel cache in `bin/uv` in Lemonade's cache directory. A wheel that two backends pin at the same URL is downloaded and stored once. Equal files of different wheels are stored once too, such as a tool that did not change between two versions of Triton. Most of the space goes to Torch and the ROCm SDK, whose large files differ in every release. So the real saving comes when `thenoise:rocm` and `sglang:rocm` pin the same ROCm, Torch and Python versions. `lemonade backends uninstall thenoise:rocm` keeps `bin/uv`; delete it to reclaim the space once no backend uses it.

## Install from a wheel directory

This is for testing a TheNoise version before its release. It needs a Lemonade source checkout, git, gcc and readelf.

1. Build the directory from a TheNoise checkout:

   ```bash
   python3 tools/thenoise_rocm_profile.py build --source ../thenoise --target gfx1151 --out thenoise-gfx1151
   ```

   `--target` is a GPU family: `gfx103X`, `gfx110X`, `gfx1150`, `gfx1151`, `gfx1152` or `gfx120X`. The directory holds three wheels and `lemonade-profile.json`, which pins them and every other wheel by URL, SHA-256 and size:

   - `thenoise`, from the checkout's committed and modified files
   - `rocm`, a package Torch requires and AMD publishes only as source
   - `lemonade-triton-hip`, the piece of Triton that would otherwise be compiled on the user's machine and need a C compiler there

   Torch, ROCm and comfy-kitchen have the versions named in the checkout's `build-scripts/build_portable.sh`. Other packages take the versions `sglang:rocm` pins, where TheNoise allows them. The build stops if the checkout's launcher sets a variable that Lemonade does not know. The first build downloads several GB, kept in `thenoise-gfx1151-work`. Later builds still read about 3 GB from AMD's index, because it lists no hashes and uv computes them itself.

2. Copy the directory to `thenoise-local` in Lemonade's cache directory: `~/.cache/lemonade/thenoise-local` for a `lemond` run by your user, `/var/cache/lemonade/thenoise-local` for the systemd service. To use another location, start `lemond` with `LEMONADE_THENOISE_ROCM_PROFILE` set to the directory or to its `lemonade-profile.json`. The variable takes precedence.

3. Run `lemonade backends install thenoise:rocm`. The installed version is marked `local`.

To return to the published build, remove `thenoise-local` or unset the variable, then install again.

## Publish a build

1. Check out the TheNoise release, download its `thenoise` wheel, and build the directory of each GPU family with both. `--base-url` names where the wheels will be published. With it, the tool also writes `lemonade-profile-<family>.json`, which names every wheel by URL:

   ```bash
   python3 tools/thenoise_rocm_profile.py build --source ../thenoise --target gfx1151 --out thenoise-gfx1151 \
     --wheel thenoise-0.21.0-py3-none-any.whl \
     --base-url https://github.com/lemonade-sdk/thenoise/releases/download/<tag>
   ```

2. Test the directory on the hardware, then add the `rocm` and `lemonade-triton-hip` wheels to that release. They are the same files for every GPU family.
3. Pin each profile. This downloads every wheel and checks its SHA-256 and size:

   ```bash
   python3 tools/thenoise_rocm_profile.py pin lemonade-profile-gfx1151.json --write-resource
   ```

The Torch and ROCm URLs must be permanent, because Lemonade downloads from them for as long as a release pins the profile. Update `thenoise.rocm` in `backend_versions.json`, which also names the Windows bundle, in the same change; a test fails while a profile holds another TheNoise version.
