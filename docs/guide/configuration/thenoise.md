# TheNoise Backend Options

[TheNoise](https://github.com/lemonade-sdk/thenoise) is Lemonade's PyTorch engine for images, video and 3D models. Its command-line options are listed in the [CLI guide](../cli.md#thenoise-thenoise-recipe). This page covers how `thenoise:rocm` and `thenoise:cuda` are installed.

## Install

```bash
lemonade backends install thenoise:rocm
```

Both backends run in a locked Python environment, on Linux and Windows x86_64. Every TheNoise release carries a `thenoise-manifest.json` that names the exact wheels of each build by URL, SHA-256 and size, along with the Python version and the variables TheNoise needs. Lemonade reads the manifest of the release it installs, picks the build for the platform, and installs it with a pinned [uv](https://github.com/astral-sh/uv). Nothing is resolved or built on your machine, so no system Python, ROCm or C compiler is needed. Linux needs the glibc version the manifest states.

For `thenoise:rocm`, the environment holds AMD's GPU-specific wheels for every supported GPU in the system. After you add a GPU of another kind, the next install or model load adds its wheels.

The new environment becomes active only after TheNoise has started in it and PyTorch has computed on the GPU. A failed or cancelled install keeps the previous one. After a Lemonade update that pins a new TheNoise, the next install or model load downloads it; without a connection, the installed version keeps running. A release bundle from an older Lemonade also keeps running until an environment replaces it, and is then removed.

### Choose a version

`thenoise.rocm_bin` and `thenoise.cuda_bin` select what runs:

| Value | Effect |
|---|---|
| `builtin` | The release this Lemonade pins |
| `latest` | The newest TheNoise release |
| A release tag | That release. It must have a `thenoise-manifest.json` |
| A path | Your own TheNoise build: the directory that holds its launcher |

A new release may change its PyTorch, ROCm or comfy-kitchen version or its environment variables without a Lemonade update, because the manifest carries all of them.

### What it shares with other backends

An environment hard-links its files from the wheel cache in `bin/uv` in Lemonade's cache directory. A wheel that two backends pin at the same URL is downloaded and stored once, and so are equal files of different wheels. Most of the space goes to PyTorch and the ROCm SDK, whose large files differ in every release. So the real saving comes when `thenoise:rocm` and [`sglang:rocm`](sglang.md) use the same ROCm, PyTorch and Python versions. `lemonade backends uninstall thenoise:rocm` keeps `bin/uv`; delete it to reclaim the space once no backend uses it.

## Install from a local manifest

This is for testing a TheNoise version before its release.

1. Write the manifest from a TheNoise checkout, as described in its [development guide](https://github.com/lemonade-sdk/thenoise/blob/main/docs/development.md). The directory holds `thenoise-manifest.json` and the wheels that are published nowhere else.
2. Copy the directory to `thenoise-local` in Lemonade's cache directory: `~/.cache/lemonade/thenoise-local` for a `lemond` run by your user, `/var/cache/lemonade/thenoise-local` for the systemd service. To use another location, start `lemond` with `LEMONADE_THENOISE_MANIFEST` set to the directory or the file. The variable takes precedence.
3. Install the backend. The installed version is marked `local`.

To return to the published build, remove `thenoise-local` or unset the variable, then install again.

## Pin a new release

Set `thenoise.rocm` and `thenoise.cuda` in `backend_versions.json` to the release tag, and the SHA-256 of its manifest in `checksums.github`:

```json
"lemonade-sdk/thenoise": {
  "<tag>": { "thenoise-manifest.json": "sha256:<hash>" }
}
```

The manifest pins every other file. Its URLs must stay available for as long as a Lemonade release pins it: files on AMD's `rc` index are deleted two years after their upload.
