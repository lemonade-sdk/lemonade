# Container Backends Spec

- [Summary](#summary)
- [Design Philosophy](#design-philosophy)
- [Scope](#scope)
- [New Backend Descriptor Labels](#new-backend-descriptor-labels)
- [Class Architecture](#class-architecture)
- [Command Contract](#command-contract)
- [Setup by Install Type](#setup-by-install-type)
- [Image Updates](#image-updates)
- [Appendix A: Ramalama and AI Cockpit Conventions, and Where Lemonade Differs](#appendix-a-ramalama-and-ai-cockpit-conventions-and-where-lemonade-differs)
- [Appendix B: Halogen Launch Commands](#appendix-b-halogen-launch-commands)

## Summary

This spec describes how we will add new container backends to Lemonade.

A **container backend** is a Lemonade backend whose executable is a digest-pinned OCI image instead of a downloaded binary.

- Install, load, unload, `/system-info`, benchmarking and the backend manager work unchanged.
- The one new host requirement is a container tool on Linux: Podman first, then Docker, verified by `podman info` and `docker info`. Users will be guided to install Podman if needed.

## Design Philosophy

Lemonade follows [Ramalama](https://github.com/containers/ramalama)'s container conventions wherever they apply, and [AI Cockpit](https://github.com/kyuz0/ai-toolbox-cockpit)'s wherever the choice belongs to this hardware. A dagger (†) marks an item taken from Ramalama, a double dagger (‡) one taken from AI Cockpit, and a section mark (§) one both already share, on the item or at the end of a table cell for the whole cell. **[Appendix A](#appendix-a-ramalama-and-ai-cockpit-conventions-and-where-lemonade-differs)** sources each against Ramalama v0.24.0 and AI Cockpit v2026.9.19.1535.

## Scope

- **Platform.** Linux-only, GPU-only. Single GPU.
- **Image sources.**
  - Donato's [Docker Hub account](https://hub.docker.com/u/kyuz0) for rocmfpx, nathanw, and ds4.
  - Peonist's [ghcr.io account](https://github.com/orgs/peonist-ai/packages) for Halogen.
  - Gufo's [ghcr.io account](https://github.com/orgs/gufo-org/packages) for Gufo, built by [gufo-org/toolboxes](https://github.com/gufo-org/toolboxes).
- **Models.** Downloaded by Lemonade and mounted read-only. Mounts and privileges are Lemonade's to set.
- **Packaging.**
  - The PPA, the GitHub release .deb and .rpm, source builds and the embedded SDK tarball will natively support the container backends.
  - Lemonade's Docker image, the `lemonade-server` snap and toolbox/distrobox will support them by driving Podman or Docker on the host (see [Sandboxed Hosts](#sandboxed-hosts)).

## New Backend Descriptor Labels

Users and clients will be able to assess critical information about each backend at a glance using these two new labels.

Its **tier** is `core`, `experimental`, or `guest`, as defined by the [backend support tier policy](../adding-a-backend.md#support-tier).

Its **format** is one of:

1. `native`: backend is a compiled executable binary.
2. `python`: backend is implemented in Python and packaged for portability with a Python interpreter inside.
3. `container`: backend is implemented as an OCI container, deploys as a sandboxed image, and requires a pre-installed container tool (Podman or Docker).

Tier and format are set per backend. Examples:
- `llamacpp:rocm`: core, native
- `vllm:rocm`: experimental, python
- `halogen:rocm`: guest, container

Models of recipes with only supported experimental or guest backends should not be displayed in `/v1/models?show_all=true` until one of those backends has been installed.

> Note: tier replaces the descriptor's `experimental` boolean. `/system-info` keeps each recipe's `experimental` field, `true` when its `default_backend` has the `experimental` or `guest` tier.

## Class Architecture

`WrappedServer` is Lemonade's main primitive: a subclass per inference engine, each spawning a server subprocess and proxying HTTP to it. This spec adds the concept of a **container backend** to the existing concept of a **native backend**. This section describes the class architecture that enables native and container backends to share as many concepts as possible, while diverging where necessary.

```mermaid
flowchart TD
  R["Router"]
  W["WrappedServer subclass<br/>(one per inference engine)"]
  NP["NativeProcess"]
  CP["ContainerProcess"]
  PM["ProcessManager"]
  CM["ContainerManager<br/>(global for lemond)"]
  HP(["server process<br/>on the host"])
  CL(["podman run or docker run<br/>(child of lemond)"])
  SV(["supervisor<br/>conmon or containerd-shim"])
  KP(["server process<br/>in a container"])
  R ==>|"load(model, options)"| W
  W ==>|"ServerCommand + binary path"| NP
  W ==>|"ServerCommand + pinned image"| CP
  NP ==> PM
  PM ==>|"start_process()"| HP
  CP ==>|"ContainerRunSpec"| CM
  CM ==>|"start_process()"| CL
  CL ==>|"run request"| SV
  SV ==>|"starts"| KP
  W -.->|"HTTP over loopback"| HP
  W -.->|"HTTP to the published port<br/>or container address"| KP
```

*Rectangles are classes, rounded boxes are OS processes. Thick edges carry the command down the stack; dotted edges are the steady-state request path.*

### Container Backends

A container backend runs its server from an OCI image pinned by digest. Three pieces define it:

- Its `BackendDescriptor` names the image and the container's permissions (see [`containers` Descriptor Field](#containers-descriptor-field)).
- Its `WrappedServer` subclass passes engine settings as environment variables (see [Engine Settings](#engine-settings)).
- `backend_versions.json` pins the image's digest (see [Version Pins](#version-pins)).

#### `containers` Descriptor Field

Each `BackendDescriptor` contains the information needed to install and launch that backend, organized in a standardized format. `BackendDescriptor` gets a new struct, `ContainerPolicy`, that holds a container backend's image, and the device nodes and Linux permissions its container gets:

| Field | Required | Meaning | Adds to the run command |
| --- | --- | --- | --- |
| `image` | Yes | Where the image is published. Only `docker.io/kyuz0/*`, `ghcr.io/peonist-ai/*` and `ghcr.io/gufo-org/*` are allowed. | The image reference (see [Image](#image)) |
| `devices` | Yes | Device nodes the container can open, such as `{"/dev/dri"}`. | One `--device` per node, and `--group-add` (see [Run Options](#run-options)) |
| `cap_add` | No | Linux capabilities to give back after `--cap-drop=all`, such as `{"SYS_PTRACE"}`. | One `--cap-add` per capability |
| `user` | No | The numeric UID and GID the image runs as, such as `{1000, 1000}` for Gufo's image. Unset for an image that runs as root. | `--userns=keep-id` on rootless Podman (see [Run Options](#run-options)) |
| `former_images` | No | Repositories the image was published under before, such as `{"docker.io/kyuz0/amd-strix-halo-toolboxes"}` for Gufo. Upgrading or uninstalling the backend also removes the installed digest under each one, since the version marker records only the tag and digest. | Nothing |

Halogen's `BackendDescriptor` declares one container backend, `rocm`, for Strix Halo (`gfx1151`):

```cpp
/*support*/ {
    {"rocm", {"linux"}, {{"amd_gpu", {"gfx1151"}}}, /*device_summary*/ "AMD Strix Halo"},
},
/*containers*/ {
    {"rocm", {
        /*image*/   "ghcr.io/peonist-ai/halogen-flash-server",
        /*devices*/ {"/dev/dri", "/dev/kfd"},
        /*cap_add*/ {},
    }},
},
```

#### Engine Settings

A container backend's `WrappedServer` subclass puts engine settings in the `env` field of its `ServerCommand`, the struct that holds the program a backend runs, its flags, environment variables, model files, port and ready endpoint. Halogen's `WrappedServer` sets these variables:

| Variable | Value |
| --- | --- |
| `HALOGEN_CTX` | `ctx_size` when the user sets it, otherwise `262144` ‡ |

#### Version Pins

A container backend's entry in `backend_versions.json` is one string, `<tag>@<digest>`. Lemonade pulls the digest, and the tag records where the digest came from.

For example, the `llamacpp` entry holds a native pin and a container pin side by side:

```json
"llamacpp": {
  "vulkan": "<release tag>",
  "nathanw": "vulkan-radv-performance@sha256:<digest>"
}
```

### `ServerProcess`

`ServerProcess` is a base class that holds one running backend server. `WrappedServer` owns one while a model is loaded, under its process mutex. Unload, the watchdog and a load timeout all end it with `stop()`. After `start`, `WrappedServer` polls the command's ready endpoint at the address the process reports. Native backends use the child class `NativeProcess`, and container backends use `ContainerProcess`:

| Method | `NativeProcess` | `ContainerProcess` |
| --- | --- | --- |
| `start` | Starts the binary through `ProcessManager::start_process()` and connects to it at `127.0.0.1` | <ol><li>Removes any leftover container with the same name</li><li>Builds a `ContainerRunSpec`:<ol><li>Mounts the command's model files</li><li>Rewrites their paths to `/mnt/models`</li><li>Adds the `ContainerPolicy`'s `devices` and `cap_add`</li><li>Sets the container's network (see [Run Options](#run-options) and [Sandboxed Hosts](#sandboxed-hosts))</li></ol></li><li>Has `ContainerManager` build the `podman run` or `docker run` command</li><li>Starts that command as a child of `lemond` with `ProcessManager::start_process()`</li><li>Connects to the server at the address given in [Run Options](#run-options)</li></ol> |
| `stop` | Terminates the process | <ol><li>Runs `stop --time 10` on the container by name †: SIGTERM, then SIGKILL after 10 seconds. Stopping by name reaches the container, because the client forwards SIGTERM and SIGKILL ends only the client</li><li>Removes the container and its network</li><li>Terminates the `run` client</li></ol> |
| `handle` | The server process | The `podman run` or `docker run` client process. When `lemond` dies, the client gets SIGTERM, as a native server does, and forwards it to the container |

### `ContainerManager`

`ContainerManager` is the single object in `lemond` that runs podman or docker. It is the container counterpart of `ProcessManager`. It:

- picks the container tool (see [Tool Choice and Install Commands](#tool-choice-and-install-commands))
- detects the host `lemond` runs on, and builds the command prefix and mount sources for it (see [Sandboxed Hosts](#sandboxed-hosts))
- builds the `podman run` or `docker run` command in one function, which holds every Podman and Docker difference § (see [Command Contract](#command-contract))
- runs, stops and inspects containers by name and label †
- checks prerequisites before a load and gives each failure its fix (see [Setup Assistant](#setup-assistant))
- pulls and removes images for install and uninstall

## Command Contract

Lemonade starts each container backend with one `podman run` or `docker run` command, built by `ContainerManager::run_command()`. The command has three parts, in order: run options, the image, and the program to run inside the container. Every load logs the full command.

### Run Options

Run options are the flags between `run` and the image.

> Note: This section describes the command on a native host. [Sandboxed Hosts](#sandboxed-hosts), below, lists what changes when `lemond` runs in a Docker image, a snap or a toolbox.

These options are the same for Podman and Docker:

| Option | Value | Comes from |
| --- | --- | --- |
| `--rm`, `--init`, `--cap-drop=all`, `--security-opt=no-new-privileges` | Same for every container † | Fixed |
| `--pull=never` | Same for every container | Fixed |
| seccomp | The tool's default profile: the command passes no `seccomp` option † | Fixed |
| `--name` | `lemonade-<port>-<recipe>-<backend>-<model>`. `<port>` is the port `lemond` listens on, so `lemond` instances sharing a container daemon never remove each other's containers. The other parts keep letters, digits, `.` and `-`, double `_`, and write any other character as `_` plus its two hex digits (`user.foo/bar` becomes `user.foo_2fbar`) | The loaded model and the `lemond` port |
| `--label` | `ai.lemonade`, `ai.lemonade.recipe`, `.backend`, `.model`, `.port` † | The loaded model |
| `--network` | A private `--internal` network named after the container | Fixed |
| `-v` | `<host path>:/mnt/models/<name>:ro,z`, one per model file the command names †. A directory the command names, such as Halogen's tokenizer directory, gets one mount per file inside it at the same relative path, such as `/mnt/models/tokenizer/vocab.json` ‡. Each host path is resolved through symlinks first, so files in a Hugging Face cache, which link into the cache's `blobs/` folder, mount as the files themselves. A path that resolves to anything but a regular file or a directory, such as a socket or FIFO, is refused. `z` gives the files a shared SELinux label that every container can read, so the same model can be mounted by several containers, whether Lemonade started them or not. It does nothing on hosts without SELinux | The model's files |
| `--device` | One per node, such as `/dev/dri` § | `ContainerPolicy.devices` (see [`containers` Descriptor Field](#containers-descriptor-field)) |
| `--env HOME=/tmp` | Same for every container † | Fixed |
| `--env HIP_VISIBLE_DEVICES` | Index of the GPU whose arch is `SystemInfo::get_rocm_arch()`, only when `devices` includes `/dev/kfd` | `lemond` reads each node's `gfx_target_version` under `/sys/devices/virtual/kfd/kfd/topology/nodes` and picks the one equal to `SystemInfo::get_rocm_arch()` † |
| `--env` | Any other variables the engine needs, such as `ROCBLAS_USE_HIPBLASLT=1` or Halogen's `HALOGEN_CTX` | `ServerCommand.env`, set by the `WrappedServer` subclass |
| `--cap-add` | One per capability, only when `ContainerPolicy` sets `cap_add` ‡ | `ContainerPolicy.cap_add` |

Only rootless Podman can publish a port from an `--internal` network.

When the container tool is rootless Podman, `lemond` connects to the server at `127.0.0.1:<port>`, and the command adds:

| Option | Value | Comes from |
| --- | --- | --- |
| `--group-add` | `keep-groups` ‡, which carries the account's own `render` membership into the container. Through the account's `podman.socket`, whose API rejects `keep-groups`, `lemond` passes `--annotation run.oci.keep_original_groups=1`, the crun annotation `keep-groups` stands for, instead | `ContainerPolicy.devices` (see [`containers` Descriptor Field](#containers-descriptor-field)) |
| `--userns` | `keep-id:uid=<uid>,gid=<gid>` ‡, only when `ContainerPolicy` sets `user`. Container root is the account itself, so an image that runs as root reads the model files as their owner; an image with its own user would read them as an unmapped subordinate ID and could not open a file only its owner can read. `keep-id` maps the account onto the image's user instead | `ContainerPolicy.user` |
| `-p` | `127.0.0.1:<port>:<port>` | A free port `lemond` picks |

When the container tool is Docker or rootful Podman, `lemond` connects to the server at the container's address on its private network, and the command adds:

| Option | Value | Comes from |
| --- | --- | --- |
| `--group-add` | One per numeric group ID that owns a device node in `devices`, resolved at launch ‡. An image that runs as root opens the nodes as their owner; one with its own user needs each group, such as `video` where it owns `/dev/kfd` instead of `render` | `ContainerPolicy.devices` (see [`containers` Descriptor Field](#containers-descriptor-field)) |

### Image

The image reference is `<image>@<digest>`, from `ContainerPolicy.image` and the digest in the backend's pin (see [Version Pins](#version-pins)). Install pulls it, so a load never downloads anything.

### Program

The program is the server the container runs, with its arguments, such as `llama-server -m /mnt/models/Qwen3-4B-Q4_K_M.gguf --ctx-size 8192 --port 8001 --host 0.0.0.0`. The `WrappedServer` subclass builds it in `ServerCommand` the same way as for a native launch, with two differences:

- Model paths point to the mounted files under `/mnt/models`.
- `--host` is `0.0.0.0` instead of `127.0.0.1`, so `lemond` can reach the server from outside the container.

### Complete Example

Suppose `lemond` listens on port 13305 under the user's own account on a native host with rootless Podman, and loads the model `Qwen3-4B-GGUF` on `llamacpp:nathanw` with `ctx_size` set to 8192. `ContainerProcess` runs two commands. The first creates the container's private network, and the second starts the server:

```
podman network create --internal \
  --label ai.lemonade \
  lemonade-13305-llamacpp-nathanw-Qwen3-4B-GGUF

podman run \
  --rm \
  --init \
  --name lemonade-13305-llamacpp-nathanw-Qwen3-4B-GGUF \
  --label ai.lemonade \
  --label ai.lemonade.recipe=llamacpp \
  --label ai.lemonade.backend=nathanw \
  --label ai.lemonade.model=Qwen3-4B-GGUF \
  --label ai.lemonade.port=8001 \
  --cap-drop=all \
  --security-opt=no-new-privileges \
  --pull=never \
  --network=lemonade-13305-llamacpp-nathanw-Qwen3-4B-GGUF \
  --device /dev/dri \
  --group-add keep-groups \
  -v /home/alice/.cache/huggingface/hub/models--unsloth--Qwen3-4B-GGUF/snapshots/a1b2c3d4e5f67890a1b2c3d4e5f67890a1b2c3d4/Qwen3-4B-Q4_K_M.gguf:/mnt/models/Qwen3-4B-Q4_K_M.gguf:ro,z \
  --env HOME=/tmp \
  -p 127.0.0.1:8001:8001 \
  docker.io/kyuz0/amd-strix-halo-toolboxes@sha256:<digest> \
  llama-server \
    -m /mnt/models/Qwen3-4B-Q4_K_M.gguf \
    --ctx-size 8192 \
    --port 8001 \
    --host 0.0.0.0 \
    --jinja \
    --metrics \
    --parallel 1
```

### Sandboxed Hosts

When `lemond` runs inside the Lemonade Docker image, the `lemonade-server` snap or a toolbox, the container tool runs on the host, outside the sandbox. `ContainerManager` detects the host at startup by a marker, and treats a host with no marker as native. `ContainerManager::invocation()` builds the command prefix for every podman or docker call, and it is the one function that reads the detected host. Each host subsection lists the parts of the command it changes, and the rest of the command matches [Run Options](#run-options).

#### Lemonade Docker Image

The Lemonade Docker image (`ghcr.io/lemonade-sdk/lemonade-server`) is detected by `/.dockerenv` or `/run/.containerenv`. It runs no container tool of its own. It bundles a client for each tool, and each client reaches the host's tool through a socket the user mounts:

| Bundles | Socket the user mounts | Reaches |
| --- | --- | --- |
| The `podman` CLI | The host account's `/run/user/<uid>/podman/podman.sock`, at `/run/podman/podman.sock` | The host account's rootless Podman |
| The `docker` CLI | The host's `/var/run/docker.sock`, at the same path | The host's Docker daemon |

- The image sets `ENV CONTAINER_HOST=unix:///run/podman/podman.sock`.
- In the image, a tool counts as installed when its socket is mounted.

In the image, the server shares `lemond`'s loopback, and `lemond` connects to it at `127.0.0.1:<port>`. `lemond` inspects its own container to map each model path to its host source: a bind path, or a path in a named volume.

When the container tool is Podman, the command changes these parts:

| Part | Value |
| --- | --- |
| Prefix | `podman --remote`, with `CONTAINER_HOST` from the image |
| `--mount` for a bind path | `type=bind,src=<host path>,destination=/mnt/models/<file>,ro` |
| `--mount` for a named volume | `type=volume,src=<volume>,destination=/mnt/models/<file>,subpath=<path>,ro` |
| `--network` | `container:<lemond's container>`, in place of the private network |
| `-p` | Omitted |

When the container tool is Docker, the command changes these parts:

| Part | Value |
| --- | --- |
| Prefix | `docker`, through the mounted `/var/run/docker.sock` |
| `--mount` for a bind path | `type=bind,src=<host path>,destination=/mnt/models/<file>,ro` |
| `--mount` for a named volume | `type=volume,src=<volume>,destination=/mnt/models/<file>,volume-subpath=<path>,ro` |
| `--network` | `container:<lemond's container>`, in place of the private network |

#### `lemonade-server` Snap

The `lemonade-server` snap is detected by `SNAP_NAME`. It runs `lemond` as its `daemon` app, a system service that runs as root. A strictly confined snap runs only binaries shipped inside it, so the snap bundles a client for each tool, and the `daemon` app declares the plug that client needs:

| Bundles | Plug | Reaches |
| --- | --- | --- |
| The `podman` CLI | `podman` | The host's Podman service at `/run/podman/podman.sock`, where Podman runs as root |
| The `docker` CLI | `docker` | The daemon of the `docker` snap |

- In the snap, a tool counts as installed when its plug is connected.
- snapd's base declaration sets `deny-connection` and `deny-auto-connection` for both interfaces, so each plug needs a store declaration, and the user connects it by hand.
- The `podman` interface first shipped in snapd 2.76 ([canonical/snapd#17048](https://github.com/canonical/snapd/pull/17048), released 2026-06-19), so the `lemonade-server` snap declares `assumes: [snapd2.76]`.

Model files mount from their host paths as they are, such as `/var/snap/lemonade-server/common/...`. The snap changes the command prefix:

| Container tool | Prefix |
| --- | --- |
| Podman | `podman --remote`, with `CONTAINER_HOST=unix:///run/podman/podman.sock`, through the `podman` plug |
| Docker | `docker`, with `DOCKER_HOST` from the `docker` plug |

#### Toolbox

A toolbox is detected by `/run/.toolboxenv`. Model files mount from their host paths, with the `/run/host` prefix removed. The toolbox changes the command prefix:

| Container tool | Prefix |
| --- | --- |
| Podman | `flatpak-spawn --host podman` † |
| Docker | `flatpak-spawn --host docker` † |

## Setup by Install Type

A container backend loads only when `lemond` can reach Podman or Docker, and that tool can open the GPU's device nodes. This section specifies, for each install type, what starts the containers, what the installer sets up, and what the setup assistant checks. The install types are:

- [`lemond` Started by the User](#lemond-started-by-the-user)
- [`lemond` as a System Service](#lemond-as-a-system-service)
- [Toolbox or Distrobox](#toolbox-or-distrobox)
- [`lemonade-server` Snap](#lemonade-server-snap-1)
- [Lemonade Docker Image](#lemonade-docker-image-1)

Container backends are hidden on Windows and macOS.

### Setup Assistant

The setup assistant tells the user every setup step that is missing and how to fix it, at once. While any of its checks fails, the container backend's state is `action_required`, and it reports:

- `message`: each failed check's "Fails when" text, one per line.
- `action`: the commands that fix them, one step per line.

`/system-info` reports both fields. The Backend Manager panel in the desktop and web apps shows `message`, with a help button that copies `action`, and `lemonade backends` prints both. Checks rerun on each `/system-info` request, so the backend changes to `installable` as soon as a fix takes effect.

Each install type below lists its checks in the order they run, in one table per container tool. The `action` cells are the user's setup steps.

### Tool Choice and Install Commands

Lemonade uses Podman when it is installed, and Docker otherwise §. When neither tool is installed, the setup assistant tells the user to install Podman. The install command it gives comes from the host's `/etc/os-release`: Lemonade matches `ID`, then each word of `ID_LIKE`, against this table:

| Match | Install command |
| --- | --- |
| `debian`, which also matches Ubuntu, Linux Mint and Pop!\_OS | `sudo apt install podman` |
| `fedora`, which also matches RHEL, CentOS Stream, Rocky Linux and AlmaLinux | `sudo dnf install podman` |
| `arch`, which also matches Manjaro, EndeavourOS and CachyOS | `sudo pacman -S podman` |
| No match | "Install Podman with the host's package manager" |

### `lemond` Started by the User

The user starts `lemond` as their own account, through any of:

- a `systemctl --user` unit, `lemond-user.service`, which keeps systemd's sandboxing options and sets `CONTAINER_HOST` to the user's `podman.socket`. In a user manager those options take away what rootless Podman needs: the seccomp-based ones (`NoNewPrivileges`, `RestrictNamespaces`, `LockPersonality`, `RestrictRealtime`) set the no-new-privileges flag, which stops the setuid `newuidmap`/`newgidmap` helpers, and the mount-based ones (`PrivateTmp`, `ProtectSystem`) confine the service to a user namespace that maps only the user's own UID, not their subordinate range. So `podman` in the unit only sends requests to Podman's API service, which systemd starts from the socket outside the unit, and that service creates the containers. It resolves mount paths in the host's view, so model files must be outside the unit's private `/tmp`; the default Hugging Face cache, under the home directory, is. The containers belong to Podman's API service, not the unit: stopping the unit still stops them through `lemond`'s own shutdown, and when `lemond` alone dies, its `podman run` client gets SIGTERM and forwards it to the container, but when the whole unit is killed with SIGKILL, client included, a container keeps running until `lemond` loads the same model again.
- a shell, including a `lemond` built from source and run from its build directory
- an app that embeds `lemond`

What the user does:

- **With Podman:**
  1. Installs Podman.
  2. Adds their account to `render`, if it is not already a member.
  3. Logs out and back in.
- **With Docker:**
  1. Adds their account to the `docker` group.
  2. Logs out and back in.

Containers are started by:

| Container tool | Containers started by |
| --- | --- |
| Podman | Podman, as the account that runs `lemond`: rootless by default, or rootful when `CONTAINER_HOST` points at root's Podman socket |
| Docker | The Docker daemon that `docker` connects to (`DOCKER_HOST` or the active Docker context) |

When the container tool is Podman, the checks are:

| Check | Fails when | `action` |
| --- | --- | --- |
| Podman installed | `podman` is not on `PATH` | The install command for the host's `ID` |
| Device nodes accessible | Podman is rootless and the user's account cannot read and write `/dev/kfd` and every `/dev/dri/renderD*` node | 1. `sudo usermod -aG render $USER`<br>2. Log out and back in |
| Podman answers | `podman info` fails | `systemctl --user enable --now podman.socket` when `CONTAINER_HOST` is the account's own `podman.socket`; otherwise run `podman info` (with that `CONTAINER_HOST`, if set) and fix the error it prints |
| crun runtime | Podman is rootless and `podman info` reports an OCI runtime other than crun | The install command for crun for the host's `ID` |
| Network reachable | Podman is rootful and its network backend is CNI, which gives an internal network no gateway for `lemond` to reach the container by | Unset `CONTAINER_HOST` to use rootless Podman |

Rootless containers reach the GPU through the account's own `render` membership, which `--group-add keep-groups` carries into the container. Only crun supports `keep-groups`; runc always resets a container's supplementary groups, so under runc the device nodes are closed to the container and the engine silently falls back to the CPU. Podman installs crun by default, but on Debian and Ubuntu a host that had Docker first already has runc, which satisfies Podman's `crun | runc` dependency, so Podman runs with runc. The check therefore requires crun for rootless Podman, and the packages recommend it. Podman uses crun as soon as it is installed, so `lemond` asks `podman info` again until it reports crun instead of caching the first answer. Rootful Podman and Docker add the `render` group by its numeric ID and work with either runtime.

When the container tool is Docker, the checks are:

| Check | Fails when | `action` |
| --- | --- | --- |
| Docker reachable | `docker info` fails | 1. `sudo usermod -aG docker $USER`<br>2. Log out and back in |
| Not Docker Desktop | `docker info` reports `Docker Desktop`, whose containers run in a VM without the host GPU | The Podman install command for the host's `ID` |
| Not rootless Docker | `docker info` lists `name=rootless`, which can neither publish a port from an `--internal` network nor expose the container's address to `lemond` | The Podman install command for the host's `ID` |

### `lemond` as a System Service

The Debian (`.deb`/PPA) and Fedora (`.rpm`) packages install `lemond` as `lemond.service`, a systemd system service under the `lemonade` account. The Debian packages build from `contrib/debian`, the Fedora `.rpm`s for Fedora 43 and 44 from `src/cpp/CPackRPM.cmake`.

What the user does:

- **With Podman:** nothing; `podman` installs with the package.
- **With Docker:**
  1. Runs `sudo usermod -aG docker lemonade`.
  2. Runs `sudo systemctl restart lemond`.

What the package does:

| Action | Debian (`.deb`/PPA) | Fedora (`.rpm`) |
| --- | --- | --- |
| Adds `lemonade` to `render` with `usermod` | `lemonade-server.postinst` | `postinst-rpm` |
| Allocates `lemonade` a subordinate UID/GID range (see [`lemond.service` and rootless Podman](#lemondservice-and-rootless-podman)) | `lemonade-server.postinst` | `postinst-rpm` |
| Pulls in Podman unless Docker is installed | `debian/control` declares `Recommends: podman \| docker.io \| docker-ce` | `CPackRPM.cmake` declares `Recommends: (podman or docker or docker-ce)` |
| Pulls in crun, which rootless Podman needs for the GPU (see [`lemond` Started by the User](#lemond-started-by-the-user)) | `debian/control` declares `Recommends: crun` | `CPackRPM.cmake` declares `Recommends: crun` |

Containers are started by:

| Container tool | Containers started by |
| --- | --- |
| Podman | `lemond.service` itself, rootless, as the `lemonade` account |
| Docker | The Docker daemon that `docker` connects to (`DOCKER_HOST` or the active Docker context) |

When the container tool is Podman, the checks are:

| Check | Fails when | `action` |
| --- | --- | --- |
| Podman installed | `podman` is not on `PATH` | The install command for the host's `ID` |
| Podman answers | `podman info` fails | `systemctl --user enable --now podman.socket` when `CONTAINER_HOST` is the account's own `podman.socket`; otherwise run `podman info` (with that `CONTAINER_HOST`, if set) and fix the error it prints |
| crun runtime | Podman is rootless and `podman info` reports an OCI runtime other than crun | The install command for crun for the host's `ID` |
| Device nodes accessible | `lemonade` cannot read and write `/dev/kfd` and every `/dev/dri/renderD*` node | 1. `sudo usermod -aG render lemonade`<br>2. `sudo systemctl restart lemond` |
| Subordinate IDs allocated | Podman is rootless and `getsubids lemonade` or `getsubids -g lemonade` prints no range | Ask the host's administrator to allocate 65,536 subordinate UIDs and GIDs to `lemonade`, then `sudo systemctl restart lemond` |
| Network reachable | Podman is rootful and its network backend is CNI | 1. Remove `CONTAINER_HOST` from `/etc/default/lemond` to use rootless Podman<br>2. `sudo systemctl restart lemond` |

When the container tool is Docker, the checks are:

| Check | Fails when | `action` |
| --- | --- | --- |
| Docker reachable | `docker info` fails | 1. `sudo usermod -aG docker lemonade`<br>2. `sudo systemctl restart lemond` |
| Not Docker Desktop | `docker info` reports `Docker Desktop` | The Podman install command for the host's `ID` |
| Not rootless Docker | `docker info` lists `name=rootless` | The Podman install command for the host's `ID` |

#### `lemond.service` and rootless Podman

`lemond` runs `podman` as a child process, the same way it runs every native backend. The unit is configured to give rootless Podman what it needs:

- It lets `lemond` create user namespaces and run the setuid `newuidmap`/`newgidmap` helpers that rootless Podman relies on, by running without `NoNewPrivileges` and `RestrictNamespaces`. The unit keeps `LockPersonality`, `RestrictRealtime`, `ProtectSystem` and `ProtectHome`: systemd applies them while it still runs as root, before it switches to the `lemonade` account, so they leave the no-new-privileges flag unset and the account's user namespace unchanged.
- It leaves `XDG_RUNTIME_DIR` unset and runs without `PrivateTmp`, so Podman keeps its runtime state in the host's `/tmp` (`/tmp/storage-run-<uid>`, or `/tmp/containers-user-<uid>` before Podman 5), where Podman's own `tmpfiles.d` exempts it from age-based cleanup. The AppArmor profile that Ubuntu and Debian give `pasta` lets it write only under `/tmp`, `/run/user/<uid>` and home directories under `/home`, and `ProtectHome` hides `/run/user`. The host's `/tmp` also means `podman` run as `lemonade` outside the service finds the same runtime state: in a private `/tmp` it finds none, and Podman 5 then resets the state of containers `lemond` is running.

Rootless Podman also needs the `lemonade` account to own a subordinate UID/GID range: a block of host IDs that the container's own users map onto. `useradd` allocates one only for regular accounts, and the packages create `lemonade` as a system account (`useradd -r`), so each package's install script allocates the range right after its `useradd`:

- When `/etc/subuid` and `/etc/subgid` both already have a `lemonade` entry, the script leaves them as they are, so upgrades and reinstalls keep the existing range.
- Otherwise it reads both files, takes the highest end (start plus count) of every range in them, with a minimum of 100000, and allocates the 65,536 IDs from there to whichever file lacks a `lemonade` entry, with `usermod --add-subuids <start>-<start+65535> lemonade` and `usermod --add-subgids <start>-<start+65535> lemonade`. The range sits past every account's existing block, and `useradd` allocates later accounts past it in turn.
- When `/etc/nsswitch.conf` has a `subid:` line naming a source other than `files`, the host gets subordinate IDs from a central directory such as FreeIPA or SSSD, and the script leaves the allocation to the host's administrator. The setup assistant's "Subordinate IDs allocated" check reports a missing range.

`lemond` starts and stops the containers as children in its own cgroup, so stopping `lemond.service` tears down its containers with it.

### Toolbox or Distrobox

Running `lemond` inside a toolbox or distrobox, as the user's host account, is the same as [`lemond` Started by the User](#lemond-started-by-the-user), except for these differences:

- Every step and check applies to the host: Podman or Docker installed on the host, and the host account's groups.
- `lemond` runs the container tool through `flatpak-spawn --host` (see [Toolbox](#toolbox)).
- The Podman install command comes from the `ID` in `/run/host/etc/os-release`.
- The "Device nodes accessible" check reads the host account's groups from `flatpak-spawn --host id -nG`.

### `lemonade-server` Snap

The `lemonade-server` snap's `daemon` app runs `lemond` as root. The snap ships the `podman` and `docker` CLIs and their plugs (see [`lemonade-server` Snap](#lemonade-server-snap)).

What the user does:

- **With Podman:**
  1. Installs Podman from the distro.
  2. Runs `sudo systemctl enable --now podman.socket`.
  3. Runs `sudo snap connect lemonade-server:podman :podman`.
- **With Docker:**
  1. Installs the `docker` snap.
  2. Runs `sudo snap connect lemonade-server:docker docker:docker-daemon`.

Containers are started by:

| Container tool | Containers started by |
| --- | --- |
| Podman | The host's Podman, running as root, through the `podman` plug |
| Docker | The daemon of the `docker` snap, through the `docker` plug |

When the container tool is Podman, the checks are:

| Check | Fails when | `action` |
| --- | --- | --- |
| Podman installed | Neither the `podman` plug nor the `docker` plug is connected | 1. The install command for the `ID` in `/var/lib/snapd/hostfs/etc/os-release`, the host's copy, which the snap reads through its `system-observe` plug<br>2. `sudo systemctl enable --now podman.socket`<br>3. `sudo snap connect lemonade-server:podman :podman` |
| Podman reachable | `/run/podman/podman.sock` does not answer | `sudo systemctl enable --now podman.socket` |

When the container tool is Docker, the checks are:

| Check | Fails when | `action` |
| --- | --- | --- |
| Docker reachable | The `docker` snap's daemon does not answer | `sudo snap start docker` |

### Lemonade Docker Image

The Lemonade Docker image's entrypoint runs `lemond` inside that container. The image bundles the `podman` and `docker` CLIs (see [Lemonade Docker Image](#lemonade-docker-image)).

What the user does:

- **With Podman:**
  1. Runs `systemctl --user enable --now podman.socket` on the host.
  2. Adds the host account to `video` and `render`, if it is not in both.
  3. Logs out and back in.
  4. Adds `-v /run/user/<uid>/podman/podman.sock:/run/podman/podman.sock` to the command that starts the Lemonade image.
- **With Docker:** adds `-v /var/run/docker.sock:/var/run/docker.sock` to the command that starts the Lemonade image.

Containers are started by:

| Container tool | Containers started by |
| --- | --- |
| Podman | The host account's rootless Podman, through its `podman.sock` mounted into the container |
| Docker | The host's Docker daemon, through `/var/run/docker.sock` mounted into the container |

Every fix here is a new section of `docs/guide/install/docker.md`, "Container Backends", at `https://lemonade-server.ai/docs/guide/install/docker/#container-backends`, and the table cells shorten its URL to `docker/#container-backends`. It gives the user's steps with the complete `docker run` command for each tool.

When the container tool is Podman, the checks are:

| Check | Fails when | `action` |
| --- | --- | --- |
| Podman installed | No socket is mounted at `/run/podman/podman.sock` or `/var/run/docker.sock` | `docker/#container-backends` |
| Podman reachable | `/run/podman/podman.sock` does not answer | `docker/#container-backends` |
| Own container visible | `lemond` cannot inspect its own container through the socket | `docker/#container-backends` |

When the container tool is Docker, the checks are:

| Check | Fails when | `action` |
| --- | --- | --- |
| Docker reachable | `/var/run/docker.sock` does not answer | `docker/#container-backends` |
| Own container visible | `lemond` cannot inspect its own container through the socket | `docker/#container-backends` |

### SELinux Check

A container backend whose `devices` include `/dev/kfd` runs one more check before the checks for its install type. The SELinux policy on some Fedora releases lets a container read and write `/dev/kfd` but not map it, so ROCm fails at its first GPU operation. Hosts without SELinux, such as Ubuntu, have no `/sys/fs/selinux` and pass the check:

| Check | Fails when | `action` |
| --- | --- | --- |
| SELinux allows GPU mapping | SELinux is enforcing (`/sys/fs/selinux/enforce` is `1`) and the `container_use_devices` boolean is off (the first value in `/sys/fs/selinux/booleans/container_use_devices` is `0`) | `sudo setsebool -P container_use_devices 1` |

### Halogen Kernel Check

`halogen:rocm` runs two more checks before the checks for its install type. Halogen needs Linux 6.18.4 or newer, built with `CONFIG_HSA_AMD_SVM`. `lemond` checks for both on the KFD node whose `gfx_target_version` is `110501`, reading its `properties` under `/sys/devices/virtual/kfd/kfd/topology/nodes`. A kernel too old to report `cwsr_size` or `ctl_stack_size` fails the second check:

| Check | Fails when | `action` |
| --- | --- | --- |
| Kernel built with SVM | `capability & 0x08000000` is `0` | Install Linux 6.18.4 or newer, built with `CONFIG_HSA_AMD_SVM` |
| Kernel has the `gfx1151` fixes | `cwsr_size` is not `ctl_stack_size + (simd_count / 2) * 479232` | Install Linux 6.18.4 or newer |

## Image Updates

A new workflow, `.github/workflows/validate_containers.yml`, keeps every container backend on the newest image upstream publishes. It runs weekly, every Sunday at 18:00 UTC, and on every pull request that changes a pin or a backend descriptor, where it only checks that each pin can still be resolved.

A pin whose tag carries version numbers moves to the highest-numbered tag of the same shape: `0.18.22` moves to `0.18.23`, and `rocm-10.0-rocmfpx` to `rocm-10.1-rocmfpx`, but never to a timestamped build such as `rocm-10.0-rocmfpx_20261103T122023`. A tag with no numbers, such as `vulkan-radv-performance`, keeps its name. Every pin then moves to its tag's newest digest. The workflow then opens one pull request with the new pins, the same way `validate_llamacpp.yml` does, and `test-container-backends` validates them on Devlab Dispatch's Strix Halo 128 GB Linux runners. Each starting tag for a kyuz0 image is the one AI Toolbox Cockpit runs for the same engine on the same GPU, such as `vulkan-radv-performance` for `llamacpp:nathanw`. Halogen pins its release tag, such as `0.18.22`, because AI Cockpit's `latest` names no version. Gufo pins the `X.Y.Z` tag that [gufo-org/toolboxes](https://github.com/gufo-org/toolboxes) publishes for each stable Gufo release, such as `0.34.0`, so a bump names the new Gufo version. The same pin installs `gufo:rocm` on Windows, where it is a native backend: Lemonade downloads `gufo-v0.34.0-windows-x86_64.zip` from Gufo's `v0.34.0` release, which the same release job publishes. The toolboxes image can appear hours before the release attaches that zip; until it does, the workflow keeps Gufo's previous pin, so Linux and Windows never run different Gufo versions.

## Appendix A: Ramalama and AI Cockpit Conventions, and Where Lemonade Differs

[Ramalama](https://github.com/containers/ramalama) (Red Hat) has run llama.cpp in Podman and Docker containers across Fedora, RHEL, Ubuntu, macOS and WSL for two years. [AI Toolbox Cockpit](https://github.com/kyuz0/ai-toolbox-cockpit) (Donato Capitella) is the terminal app that launches these same images, Halogen included, and is where each engine's device access comes from. Ramalama answers how to run a model in a container at all; AI Cockpit answers what this hardware in particular needs. Every row is read from source (Ramalama at v0.24.0, AI Cockpit at v2026.9.19.1535), not from either README, one of which overstates its defaults (last row). Each †, ‡ or § in the body points at a row here. The last column says whether Lemonade is the same as, stricter than or looser than each, and why.

| Convention | Ramalama (code, v0.24.0) | AI Cockpit (code, v2026.9.19.1535) | Lemonade compared with both |
| --- | --- | --- | --- |
| Container tool choice | `get_default_engine()`: podman then docker on PATH; `RAMALAMA_CONTAINER_ENGINE` and a config key override; `/run/.toolboxenv` means no container tool inside the sandbox | `detect_container_engines()` returns podman then docker from PATH; `DBX_CONTAINER_MANAGER` pins the container tool for Distrobox only | **Same as both** §: Podman, then Docker. Lemonade reads no override setting until a user needs one. |
| Ownership | Every container carries `--label ai.ramalama` plus `.model`, `.engine`, `.runtime`, `.port`, `.command`; `ps -a --filter label=` finds them; `stop_container` works on that set | No labels. One fixed container name per backend, such as `ai-toolbox-cockpit-halogen-server`; `ps -a` output is parsed and matched by name | **Same as Ramalama** †, with the `ai.lemonade` labels in the [Command Contract](#command-contract). **More robust than AI Cockpit:** the labels find every container `lemond` started, including ones a crash left behind, and a name per model lets several models run at once. |
| Hardening | `--cap-drop=all --security-opt=no-new-privileges --init --env=HOME=/tmp --rm` | `--rm -it` everywhere; `--cap-drop` and `no-new-privileges` on Halogen alone, and there only `NET_ADMIN` and `NET_RAW`; no `--init`, no `HOME=/tmp` | **Same as Ramalama** †: the identical set, on every container. **Stricter than AI Cockpit**, which drops two capabilities, on Halogen alone. |
| SELinux | `--security-opt=label=disable` unless `--selinux`, which relabels mounts with `z` | `label=disable` plus `--userns=keep-id` on Podman for every backend except Halogen | **Same as Ramalama's `--selinux` mode** †: SELinux stays on, and each model mount is relabeled with `z`, the shared label, so several containers can read the same Hugging Face cache files and the user's own programs still can. **Stricter than AI Cockpit** for every backend but Halogen, where both keep SELinux on. |
| Seccomp | Never passed; podman or docker's default profile applies | `seccomp=unconfined` in every GPU runtime profile, `halogen-strix-halo` included | **Same as Ramalama** †: the tool's default profile. **Stricter than AI Cockpit**, which turns the filter off. DS4 and Halogen both load and answer under the default on `gfx1151`. |
| Device access | No such concept; one code path per accelerator family | `runtime_profiles` in `toolboxes.json`: `amd-rocm`, `amd-rocm-hipblaslt`, `amd-rocm-keep-groups`, `vulkan`, `intel-level-zero`, `nvidia-gb10`, `halogen-strix-halo` | **Same as AI Cockpit** ‡: each `ContainerPolicy` grants the devices and permissions AI Cockpit's profile grants that engine, including what its DS4 runner adds inline, except `--ipc=host` for DS4 and Halogen and `--ulimit memlock=-1:-1` for Halogen, which they run without. Ramalama has no per-engine equivalent. |
| Groups | `--group-add keep-groups` on Podman only when `--keep-groups` is passed; no group flags otherwise | `--group-add video --group-add render` in every GPU profile, rewritten to `--group-add keep-groups` on Podman by `upgrade_groups_for_podman()` | **Same as AI Cockpit** ‡ on Podman: `keep-groups`. **More robust than AI Cockpit** on Docker: Lemonade passes the numeric IDs of the groups that own the device nodes, which always match them, where a group name resolves in the image's `/etc/group` and may be missing or numbered differently. |
| Model mount | `--mount=type=bind,src=<blob>,destination=<MNT_DIR>/<file>,ro` with `MNT_DIR = "/mnt/models"`, one per file the model needs | The whole models directory as `-v <dir>:/models:ro` for llama.cpp, DS4, vLLM and R9V; per file for Halogen only | **Same as Ramalama** †: one read-only mount per file under `/mnt/models`, resolved through symlinks the way Ramalama mounts the blob, written as `-v` because Docker's `--mount` cannot relabel. **Same as AI Cockpit** ‡ for a directory such as Halogen's tokenizer: one mount per file inside it. **Stricter than AI Cockpit** for llama.cpp and DS4, where the whole models directory is mounted and every model in it is readable. |
| Port | `-p <host><port>:<port>`, where `host` comes from `--host` and defaults to `::`, so the published address is every interface | `-p 127.0.0.1:<port>:<port>` while the host field stays at localhost, `-p <port>:<port>` once it is set to `0.0.0.0`; Halogen publishes nothing | **Stricter than both:** always `127.0.0.1:<port>:<port>`, so only the local machine reaches the API. Ramalama publishes on every interface by default, and AI Cockpit does once the user sets the host field to `0.0.0.0`. |
| Devices | Whole `/dev/dri` and `/dev/kfd`, never individual render nodes; `check_rocm_amd()` picks the AMD GPU from the KFD topology by largest VRAM and exports `HIP_VISIBLE_DEVICES` | The same whole device nodes, from the profile; `HIP_VISIBLE_DEVICES` is a text field the user fills in, with no detection at all | **Same as both** § for the device nodes. **More robust than both** for GPU choice: `lemond` picks the GPU whose `gfx_target_version` matches `SystemInfo::get_rocm_arch()` †, where Ramalama picks the GPU with the most VRAM, and AI Cockpit uses whatever the user types. |
| Pull policy | Explicit `--pull` on every run, default `newer`; Docker gets a pre-pull | Tags, never digests, in all 27 toolbox records; Halogen follows `:latest` and re-pulls with `--pull=always` before every launch | **Stricter than both:** `--pull=never` with digest pins, so every load runs the exact image that passed validation, and install is the only step that downloads. Ramalama pulls newer images by default, and AI Cockpit re-pulls Halogen's `:latest` before every launch. |
| Readiness | TCP connect to `127.0.0.1:<port>`, then `wait_for_healthy` polls `/health` and requires the model alias in `/models`; container logs attached on timeout | None. The server runs in the foreground and the operator reads its output | **Looser than Ramalama** by one check: Lemonade polls the ready endpoint in `ServerCommand` (`/health`, or `/v1/models` for DS4, which has no `/health`) and skips Ramalama's check that `/models` lists the model, because one readiness path for native and container backends outweighs it. **Stricter than AI Cockpit**, which checks nothing. |
| Stop and sweep | `stop -t=0`, then `rm`; `containers()` lists by label | `rm -f <fixed name>` before the run and again after it; no sweep, since nothing is meant to outlive the foreground process | **More robust than both:** Lemonade stops by name † and gives the engine 10 seconds to exit cleanly before SIGKILL, where Ramalama kills it at once. |
| Dry run | `--dryrun` / `--dry-run`: "show container runtime command without executing it" | Not a flag but the only path: every launch prints the exact command and waits for confirmation, with `--api-key` and `HF_TOKEN` redacted | **Same as both:** every load logs the full command, which shows the same information. Confirming a launch before it runs is left to clients, because `lemond` is a server. |
| Docker vs Podman | One `run` builder with per-tool branches (`keep-groups`, `--add-host host.docker.internal=host-gateway`, `ps` format instead of `--noheading`) | Per-tool helpers around one builder: `upgrade_groups_for_podman`, `adapt_nvidia_runtime_args` turning `--runtime` into `--gpus all`, per-node `--device` for Docker's RDMA | **Same as both** §: one function builds the run command and holds every Podman and Docker difference. |
| Network | No `--network` unless asked; Docker gets `--add-host host.docker.internal=host-gateway`; `--network=none` is used only for builds | `--network=none` for Halogen and for R9V's extraction step, nothing for the rest. The Halogen API is reached by a host listener that pipes each accepted socket through `podman/docker exec -i` to container loopback | **Stricter than Ramalama**, which gives each container full network access: each Lemonade container gets its own `--internal` network with no route out. **Same as AI Cockpit** in effect: in both, only the local machine reaches the API and the engine cannot reach the internet. Lemonade connects over HTTP, as it does to every backend, where AI Cockpit relays each connection through `exec`. |
| Sandboxed self | In a Toolbox, podman/docker and GPU tools run on the host via `flatpak-spawn --host`; `TMPDIR` moves to a host-visible path | Not handled. AI Cockpit is what creates Toolbx and Distrobox containers, and expects to be run on the host | **Same as Ramalama** † in a toolbox: `flatpak-spawn --host`, extended to the Lemonade Docker image and the `lemonade-server` snap in `ContainerManager::invocation()`. **More robust than AI Cockpit**, which runs only on the host. |
| Not adopted | README claims `--network=none`, `run` with `--rm`, `selinux=true` and `pull=missing`; the code does none of these by default | The README matches the code on every flag checked here | **Stricter than Ramalama:** `test/cpp/test_container_manager.cpp` asserts the Run Options in CI, so the documented defaults and the code stay in step. **Same as AI Cockpit**, whose README matches its code. |

**What AI Cockpit gives an operator that Lemonade, with this spec implemented, still would not:**

- **Three engines Lemonade has no recipe for at all:** vLLM on Strix Halo and GB10, carrying the image's own per-model launch recipe; ComfyUI image workflows; and R9V for the R9700.
- **Non-AMD images:** NVIDIA GB10 (llama.cpp CUDA 13, DS4 CUDA 13, vLLM nightly) and Intel Arc B70 (SYCL and Vulkan). This spec is one AMD GPU on Linux.
- **More than one GPU, and more than one host:** DS4 coordinator and worker roles with tensor parallelism over TCP or RoCE, InfiniBand passed through automatically wherever `/dev/infiniband` exists, and R9V across two R9700s.
- **A shell inside the toolbox:** create, update, enter and delete Toolbx and Distrobox containers. Lemonade only ever starts a server, so the image's compilers, profilers and CLI tools stay out of reach.
- **Launch settings someone has already tested:** `recommended_use` profiles naming the platform and model they were validated on, benchmark-derived batch and ubatch values keyed to the job that produced them, and a warning before launch when you deviate from them.
- **Integrity and licensing at download time:** SHA256 per file, the model's license shown in the download confirmation, and multi-step preparation such as R9V's PLE extraction.

Out of scope but not precluded: Ramalama emits Quadlet, Kubernetes and Compose files from the same run spec. `ContainerRunSpec` is plain data, so a later emitter needs no backend changes, which is the property Mario asked the design to keep.

## Appendix B: Halogen Launch Commands

This appendix shows the exact commands Lemonade and AI Toolbox Cockpit run to launch Halogen, the most scrutinized engine, so that reviewers can compare them flag by flag. Both launch the same model: Qwen3.8-Flash-Next v2 with the vision tower, which is Lemonade's `Qwen3.8-Flash-Next-Halogen` and AI Cockpit's `qwen38-flash-next-v2-vision` bundle. Both use rootless Podman, each tool's default settings, and a user named `alice`.

Lemonade's command is the one this spec defines: [Command Contract](#command-contract) applied to Halogen's `ContainerPolicy` and version pin in [Container Backends](#container-backends), with the model files and variables that Halogen's `ServerCommand` names. AI Cockpit's command is the output of its `build_server_cmd()` at commit `95dbd52` with its Server Mode defaults.

Each row holds the options that serve one purpose. Where the options differ, the last column says whether Lemonade's are stricter, looser or the same as AI Cockpit's, and why. `<snapshot>` stands for `/home/alice/.cache/huggingface/hub/models--peonist-ai--halogen-qwen3.8-flash-next/snapshots/20a9be6d7ba9e2ded47aa0193f14fc463b93add9`:

| Aspect | Lemonade | AI Toolbox Cockpit | Lemonade compared with AI Cockpit |
| --- | --- | --- | --- |
| Lifecycle | <code>podman run --rm</code> | <code>podman run --rm -it</code> | **Same.** `-it` only connects the server to a terminal, and `lemond` runs in the background without one. |
| Init | <code>--init</code> | Not passed | **More robust.** Unloading a model always stops Halogen within 10 seconds. Without `--init`, Halogen may ignore the stop request, and Podman then kills it after the 10 seconds. |
| Home directory | <code>--env HOME=<wbr>/<wbr>tmp</code> | Not passed | **Same.** Nothing shows that Halogen writes to its home directory. |
| Identity | <code>--name lemonade-halogen-rocm-Qwen3.8-Flash-Next-Halogen</code><br><code>--label ai.lemonade</code><br><code>--label ai.lemonade.recipe=<wbr>halogen</code><br><code>--label ai.lemonade.backend=<wbr>rocm</code><br><code>--label ai.lemonade.model=<wbr>Qwen3.8-Flash-Next-Halogen</code><br><code>--label ai.lemonade.port=<wbr>8001</code> | <code>--name ai-toolbox-cockpit-halogen-server</code> | **Same.** Names and labels grant no access. Lemonade needs a name per model because it runs several models at once. |
| Privileges | <code>--cap-drop=<wbr>all</code><br><code>--security-opt=<wbr>no-new-privileges</code> | <code>--cap-drop=<wbr>NET_ADMIN</code><br><code>--cap-drop=<wbr>NET_RAW</code><br><code>--security-opt no-new-privileges</code> | **Stricter.** Halogen loses every special permission, where AI Cockpit leaves it most of Podman's defaults, such as changing file owners. Halogen runs without them. |
| SELinux | `z` on each model mount (see Model files) | Not passed | **Same.** SELinux confines both containers. |
| Seccomp | Not passed | <code>--security-opt seccomp=<wbr>unconfined</code> | **Stricter.** Podman's default filter blocks the rarely needed system calls that kernel attacks rely on, and Halogen runs under it. AI Cockpit turns the filter off. |
| Network | 1. Before the run: `podman network create --internal --label ai.lemonade lemonade-halogen-rocm-Qwen3.8-Flash-Next-Halogen`<br>2. On the run: `--network=lemonade-halogen-rocm-Qwen3.8-Flash-Next-Halogen` `-p 127.0.0.1:8001:8001` | 1. On the run: `--network=none`<br>2. For each API connection, a listener on the host at `127.0.0.1:8731` runs `podman exec -i ai-toolbox-cockpit-halogen-server python3 -I -u -c '<relay script>' 8731` and relays the connection through it | **Same.** In both, only the local machine can reach the API, and Halogen cannot reach the internet. |
| GPU access | <code>--device /<wbr>dev/<wbr>dri</code><br><code>--device /<wbr>dev/<wbr>kfd</code><br><code>--group-add keep-groups</code> | <code>--device /<wbr>dev/<wbr>kfd</code><br><code>--device /<wbr>dev/<wbr>dri</code><br><code>--group-add keep-groups</code> |  |
| GPU selection | <code>--env HIP_VISIBLE_DEVICES=<wbr>0</code> | Not passed | **More robust.** Halogen always runs on the Strix Halo. On a machine with a second AMD GPU, AI Cockpit can put it on the other GPU, where the image cannot run. |
| Memory | Not passed | <code>--ipc=<wbr>host</code><br><code>--ulimit memlock=<wbr>-1:<wbr>-1</code> | **Stricter.** Halogen keeps its own IPC namespace, so it cannot reach the host's shared memory. It only locks memory when `HALOGEN_WEIGHTS_LOCK=1` is set, a troubleshooting flag that Lemonade doesn't set. |
| Model files | <code>-v &lt;snapshot&gt;/<wbr>qwen38-flash-next-v2.hgn:<wbr>/<wbr>mnt/<wbr>models/<wbr>qwen38-flash-next-v2.hgn:<wbr>ro,z</code><br><code>-v &lt;snapshot&gt;/<wbr>qwen38-flash-next-ngram.hgn:<wbr>/<wbr>mnt/<wbr>models/<wbr>qwen38-flash-next-ngram.hgn:<wbr>ro,z</code><br><code>-v &lt;snapshot&gt;/<wbr>tokenizer/<wbr>chat_template.jinja:<wbr>/<wbr>mnt/<wbr>models/<wbr>tokenizer/<wbr>chat_template.jinja:<wbr>ro,z</code><br><code>-v &lt;snapshot&gt;/<wbr>tokenizer/<wbr>generation_config.json:<wbr>/<wbr>mnt/<wbr>models/<wbr>tokenizer/<wbr>generation_config.json:<wbr>ro,z</code><br><code>-v &lt;snapshot&gt;/<wbr>tokenizer/<wbr>merges.txt:<wbr>/<wbr>mnt/<wbr>models/<wbr>tokenizer/<wbr>merges.txt:<wbr>ro,z</code><br><code>-v &lt;snapshot&gt;/<wbr>tokenizer/<wbr>tokenizer.json:<wbr>/<wbr>mnt/<wbr>models/<wbr>tokenizer/<wbr>tokenizer.json:<wbr>ro,z</code><br><code>-v &lt;snapshot&gt;/<wbr>tokenizer/<wbr>tokenizer_config.json:<wbr>/<wbr>mnt/<wbr>models/<wbr>tokenizer/<wbr>tokenizer_config.json:<wbr>ro,z</code><br><code>-v &lt;snapshot&gt;/<wbr>tokenizer/<wbr>vocab.json:<wbr>/<wbr>mnt/<wbr>models/<wbr>tokenizer/<wbr>vocab.json:<wbr>ro,z</code><br><code>-v &lt;snapshot&gt;/<wbr>qwen38-flash-next-vision.hgn:<wbr>/<wbr>mnt/<wbr>models/<wbr>qwen38-flash-next-vision.hgn:<wbr>ro,z</code><br><code>--env HALOGEN_CHECKPOINT=<wbr>/<wbr>mnt/<wbr>models/<wbr>qwen38-flash-next-v2.hgn</code><br><code>--env HALOGEN_NGRAM_TABLE=<wbr>/<wbr>mnt/<wbr>models/<wbr>qwen38-flash-next-ngram.hgn</code><br><code>--env HALOGEN_TOKENIZER=<wbr>/<wbr>mnt/<wbr>models/<wbr>tokenizer</code><br><code>--env HALOGEN_VISION_TOWER=<wbr>/<wbr>mnt/<wbr>models/<wbr>qwen38-flash-next-vision.hgn</code> | <code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>qwen38-flash-next-v2.hgn:<wbr>/<wbr>models/<wbr>qwen38-flash-next-v2.hgn:<wbr>ro</code><br><code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>qwen38-flash-next-ngram.hgn:<wbr>/<wbr>models/<wbr>qwen38-flash-next-ngram.hgn:<wbr>ro</code><br><code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>tokenizer/<wbr>chat_template.jinja:<wbr>/<wbr>models/<wbr>tokenizer/<wbr>chat_template.jinja:<wbr>ro</code><br><code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>tokenizer/<wbr>generation_config.json:<wbr>/<wbr>models/<wbr>tokenizer/<wbr>generation_config.json:<wbr>ro</code><br><code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>tokenizer/<wbr>merges.txt:<wbr>/<wbr>models/<wbr>tokenizer/<wbr>merges.txt:<wbr>ro</code><br><code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>tokenizer/<wbr>tokenizer.json:<wbr>/<wbr>models/<wbr>tokenizer/<wbr>tokenizer.json:<wbr>ro</code><br><code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>tokenizer/<wbr>tokenizer_config.json:<wbr>/<wbr>models/<wbr>tokenizer/<wbr>tokenizer_config.json:<wbr>ro</code><br><code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>tokenizer/<wbr>vocab.json:<wbr>/<wbr>models/<wbr>tokenizer/<wbr>vocab.json:<wbr>ro</code><br><code>-v /<wbr>home/<wbr>alice/<wbr>halogen-models/<wbr>qwen38-flash-next-vision.hgn:<wbr>/<wbr>models/<wbr>qwen38-flash-next-vision.hgn:<wbr>ro</code><br><code>-e HALOGEN_CHECKPOINT=<wbr>/<wbr>models/<wbr>qwen38-flash-next-v2.hgn</code><br><code>-e HALOGEN_TOKENIZER=<wbr>/<wbr>models/<wbr>tokenizer</code><br><code>-e HALOGEN_CK_OVERLAY=<wbr>none</code><br><code>-e HALOGEN_NGRAM_TABLE=<wbr>/<wbr>models/<wbr>qwen38-flash-next-ngram.hgn</code><br><code>-e HALOGEN_VISION_TOWER=<wbr>/<wbr>models/<wbr>qwen38-flash-next-vision.hgn</code> | **Same.** Both mount only Halogen's files, read-only, one mount per file. Lemonade also relabels them with `z` so SELinux lets the container read them. AI Cockpit's `HALOGEN_CK_OVERLAY=none` has no effect, because v2 takes no overlay. |
| Engine settings | <code>--env HALOGEN_API_PORT=<wbr>8001</code><br><code>--env HALOGEN_CTX=<wbr>262144</code> | <code>-e HALOGEN_API_PORT=<wbr>8731</code><br><code>-e HALOGEN_CTX=<wbr>262144</code><br><code>-e HALOGEN_KV_POOL_POSITIONS=<wbr>524288</code><br><code>-e HALOGEN_KV_SLOTS=<wbr>4</code><br><code>-e HALOGEN_PROMPT_CACHE=<wbr>2</code> | **Same.** Halogen's defaults for the pool, slots and prompt cache are AI Cockpit's values at this context, and the pool follows a smaller `ctx_size` down. Only the port differs: `lemond` picks a free port for each load because it runs several servers at once. |
| Image | <code>--pull=<wbr>never</code><br><code>ghcr.io/<wbr>peonist-ai/<wbr>halogen-flash-server@<wbr>sha256:<wbr>&lt;digest&gt;</code> | <code>--pull=<wbr>always</code><br><code>ghcr.io/<wbr>peonist-ai/<wbr>halogen-flash-server:<wbr>latest</code> | **Stricter.** Lemonade runs the exact image that passed validation, and it changes only through a reviewed pull request. AI Cockpit runs whatever `latest` is at launch. |
