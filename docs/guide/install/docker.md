# Running Lemonade in Docker

## Quick Start with Docker

> You may need additional configuration depending on your environment.

Images are published to `ghcr.io/lemonade-sdk/lemonade-server` under three rolling tags:

| Tag | Contents |
|-----|----------|
| `latest` | The current stable release. |
| `candidate` | The current release candidate, rebuilt on every push to the release branch. |
| `edge` | The tip of `main`. |

Every stable release also has a `v<version>` tag and every candidate a `candidate-v<version>` tag.

> **Security note**
>
> The container runs `lemond` as an unprivileged user and binds `0.0.0.0`
> *inside* the container (required for Docker port publishing to work). The
> examples below use `-p 13305:13305`, which exposes the **unauthenticated** API
> on every host interface. To limit exposure:
> - Publish to host loopback only: `-p 127.0.0.1:13305:13305`.
> - Require authentication by setting `-e LEMONADE_API_KEY=<key>`.

### Docker Run with Default Configuration

```bash
docker run -d \
  --name lemonade-server \
  -p 13305:13305 \
  -v lemonade-cache:/opt/lemonade/.cache/huggingface \
  -v lemonade-llama:/opt/lemonade/llama \
  -v lemonade-data:/opt/lemonade/.cache/lemonade \
  -v lemonade-config:/opt/lemonade/.config/lemonade \
  ghcr.io/lemonade-sdk/lemonade-server:latest
```

> **Upgrading from an older version?**
>
> If you're upgrading from an image that ran as root (versions prior to v10.10.1), your existing named volumes may still be owned by root. The new image runs as UID 10001 and will fail to write to root-owned volumes. Fix ownership with helper containers:
>
> ```bash
> docker run --rm -v lemonade-cache:/v ubuntu:24.04 chown -R 10001:10001 /v
> docker run --rm -v lemonade-llama:/v ubuntu:24.04 chown -R 10001:10001 /v
> docker run --rm -v lemonade-data:/v ubuntu:24.04 chown -R 10001:10001 /v
> docker run --rm -v lemonade-config:/v ubuntu:24.04 chown -R 10001:10001 /v
> ```
>
> Alternatively, remove the old volumes and let the new container recreate them:
>
> ```bash
> docker volume rm lemonade-cache lemonade-llama lemonade-data lemonade-config
> ```

### Docker Run with a Specific Port

```bash
docker run -d \
  --name lemonade-server \
  -p 4000:5000 \
  -v lemonade-cache:/opt/lemonade/.cache/huggingface \
  -v lemonade-llama:/opt/lemonade/llama \
  -v lemonade-data:/opt/lemonade/.cache/lemonade \
  -v lemonade-config:/opt/lemonade/.config/lemonade \
  ghcr.io/lemonade-sdk/lemonade-server:latest \
  ./lemond --host 0.0.0.0 --port 5000
```

> This will run the server on port 5000 inside the container, mapped to port 4000 on your host.

### Docker Run with CPU backend

To use the CPU backend, create or modify the `config.json` file in the `lemonade-config` volume:

```json
{
  "llamacpp": {
    "backend": "cpu"
  }
}
```

Then run:

```bash
docker run -d \
  --name lemonade-server \
  -p 13305:13305 \
  -v lemonade-cache:/opt/lemonade/.cache/huggingface \
  -v lemonade-llama:/opt/lemonade/llama \
  -v lemonade-data:/opt/lemonade/.cache/lemonade \
  -v lemonade-config:/opt/lemonade/.config/lemonade \
  ghcr.io/lemonade-sdk/lemonade-server:latest
```

### Docker Run with AMD GPU Passthrough using ROCm

To use the ROCm backend, create or modify the `config.json` file in the `lemonade-config` volume:

```json
{
  "llamacpp": {
    "backend": "rocm"
  }
}
```

Then run:

```bash
docker run -d \
  --name lemonade-server \
  -p 13305:13305 \
  -v lemonade-cache:/opt/lemonade/.cache/huggingface \
  -v lemonade-llama:/opt/lemonade/llama \
  -v lemonade-data:/opt/lemonade/.cache/lemonade \
  -v lemonade-config:/opt/lemonade/.config/lemonade \
  --device=/dev/kfd \
  --device=/dev/dri \
  --group-add video \
  --group-add render \
  ghcr.io/lemonade-sdk/lemonade-server:latest
```

> This will run the server using the ROCm backend as the default for llama.cpp.

> **GPU device permissions on Linux**
>
> The container runs as an unprivileged user (UID 10001), so it must belong to
> the host groups that own `/dev/kfd` and `/dev/dri` (usually `render` and
> `video`) or ROCm device access is denied. Docker resolves group *names*
> against the container's `/etc/group`, so if `--group-add render` fails, pass
> the host's numeric group ID instead. Find it on the host with:
>
> ```bash
> getent group render video
> ```
>
> Then use the numbers, e.g. `--group-add 992 --group-add 44`.

### Docker Run with AMD NPU (FastFlowLM)

The FastFlowLM (`flm`) backend needs read/write access to the NPU device node
`/dev/accel/accel0`. On the host this is usually `root:render` with mode
`0660`, and desktop sessions get access via `uaccess` ACLs, which do not
apply inside a container. If the container user (UID 10001) can't open the
device, Lemonade logs `AMD NPU found at /dev/accel/accel0 but it cannot be
opened (permission denied)` and `lemonade backends --all` reports `flm` as
`unsupported` with `NPU present but permission denied`. (Plain
`lemonade backends` hides unsupported backends, so use `--all`.)

**Rootful Docker / Podman:** pass the device and add the numeric GID of the
host group that owns it:

```bash
stat -c %g /dev/accel/accel0   # e.g. 992

docker run -d \
  --name lemonade-server \
  -p 13305:13305 \
  -v lemonade-cache:/opt/lemonade/.cache/huggingface \
  -v lemonade-llama:/opt/lemonade/llama \
  -v lemonade-data:/opt/lemonade/.cache/lemonade \
  -v lemonade-config:/opt/lemonade/.config/lemonade \
  --device=/dev/accel/accel0 \
  --group-add 992 \
  ghcr.io/lemonade-sdk/lemonade-server:latest
```

The equivalent `docker-compose.yml` lines are:

```yml
    devices:
      - /dev/accel/accel0:/dev/accel/accel0
    group_add:
      - "992"   # output of: stat -c %g /dev/accel/accel0
```

If you also pass through an AMD GPU, merge these into the existing `devices:` and
`group_add:` lists instead of adding a second `devices:`/`group_add:` key. The
accel GID is often the same as `render`'s, in which case no extra `group_add`
entry is needed.

If `/dev/accel` is bind-mounted as a volume instead of passed with `--device`,
the container's device policy blocks access (the log says `operation not
permitted`) and no `--group-add` will help; use `--device` as shown above.

> If `stat` prints `0` (the device is owned by the `root` group), adding GID 0
> gives the container user the root group. Prefer giving the device a dedicated
> group on the host (e.g. `render`) with a udev rule, then use that GID.

**Rootless Docker / Podman:** the device shows up inside the container as
`nobody:nogroup`, so `--group-add <GID>` cannot help. With rootless Podman
(crun runtime), the simplest option is `--group-add keep-groups`, which keeps
your host user's supplementary groups (e.g. `render`) in the container and
needs no host changes. Otherwise, add a narrow ACL on
the host for the host GID that the container's `lemonade` group maps to. Find
the container GID with `docker exec lemonade-server id -g` (e.g. `999`); the
host GID is `<start of your range in /etc/subgid> + <container GID> - 1`
(e.g. `100000 + 999 - 1 = 100998`). This assumes the default subordinate-ID
mapping; with `--userns=keep-id` or a custom mapping, read the actual mapping
from `cat /proc/<container PID>/gid_map` (or `podman unshare cat /proc/self/gid_map`).
Then create a host udev rule such as
`/etc/udev/rules.d/99-accel-lemonade.rules`:

```
SUBSYSTEM=="accel", KERNEL=="accel*", GROUP="render", MODE="0660", RUN+="/usr/bin/setfacl -m g:100998:rw $env{DEVNAME}"
```

and reload it:

```bash
sudo udevadm control --reload-rules && sudo udevadm trigger --subsystem-match=accel
```

> Do not use `MODE="0666"` to work around this: it gives every user on the
> host access to the NPU.

**Verify** from inside the container:

```bash
docker exec lemonade-server lemonade backends --all | grep flm   # should not be "unsupported"
# after installing flm:npu:
docker exec lemonade-server sh -c '$(find /opt/lemonade/.cache/lemonade/bin/flm -name flm -type f | head -n1) validate'
```

`flm validate` should list `NPU: /dev/accel/accel0` instead of
`No NPU device found`.

### Docker Run with AMD GPU Passthrough using ROCm on WSL

Make sure you follow install steps described in [ROCm for WSL](https://rocm.docs.amd.com/projects/radeon-ryzen/en/latest/docs/install/installrad/wsl/howto_wsl.html)

Create or modify the `config.json` file in the `lemonade-config` volume:

```json
{
  "llamacpp": {
    "backend": "rocm"
  }
}
```

Then:

```bash
docker run -d \
  --name lemonade-server \
  -p 13305:13305 \
  -v lemonade-cache:/opt/lemonade/.cache/huggingface \
  -v lemonade-llama:/opt/lemonade/llama \
  -v lemonade-data:/opt/lemonade/.cache/lemonade \
  -v lemonade-config:/opt/lemonade/.config/lemonade \
  -v /usr/lib/wsl/lib:/usr/lib/wsl/lib:ro \
  -v /opt/rocm/lib:/opt/rocm/lib:ro \
  -e LD_LIBRARY_PATH=/opt/rocm/lib:/opt/rocm/lib/rocm_sysdeps/lib:/usr/lib/wsl/lib:/usr/lib \
  --device=/dev/dxg \
  ghcr.io/lemonade-sdk/lemonade-server:latest
```

> This will run the server using the ROCm backend as the default for llama.cpp.

### Container backends through host Podman (Linux)

Use the host's rootless Podman service to run container backends from the Lemonade
Docker image. The image includes `podman-remote`; no nested container engine or
privileged Docker container is needed. This setup requires Docker and Podman
on the same Linux host, without Docker UID remapping.

On the host, follow the [rootless Podman setup](../configuration/container-backends.md#setup)
(including crun). The host account running Podman must have access to every GPU
device required by the backend, not just devices owned by `render`. For AMD,
check the owning groups with `stat -c '%n %G' /dev/kfd /dev/dri/card* /dev/dri/renderD*`.
After adding any missing groups, log out and back in and ensure the Podman user
service runs with the updated groups (restart the user manager if necessary).
Adjust the Docker `--group-add` values below if the device groups differ; these
options do not change the host Podman service's groups.

Enable the host user socket:

```bash
systemctl --user enable --now podman.socket
podman info --format '{{.Host.Security.Rootless}} {{.Host.OCIRuntime.Name}}'
```

The expected result is `true crun`. Run the following as that same non-root
host user. The example uses AMD GPU devices and a dedicated state directory:

```bash
state="$HOME/.local/share/lemonade-docker"
mkdir -p "$state/run"
chmod 700 "$state" "$state/run"
state="$(realpath "$state")"
socket_dir="${XDG_RUNTIME_DIR:-/run/user/$(id -u)}/podman"
port=13305

test -S "$socket_dir/podman.sock" && \
docker run -d --name lemonade-server \
  --network host \
  --health-cmd "curl -fsS http://127.0.0.1:$port/live || exit 1" \
  --user "$(id -u):$(id -g)" \
  --device=/dev/kfd --device=/dev/dri \
  --group-add "$(getent group render | cut -d: -f3)" \
  --group-add "$(getent group video | cut -d: -f3)" \
  -e HOME="$state" \
  -e XDG_RUNTIME_DIR="$state/run" \
  -e CONTAINER_HOST=unix:///run/host-podman/podman.sock \
  -v "$state:$state" \
  --mount "type=bind,source=$socket_dir,target=/run/host-podman,readonly" \
  ghcr.io/lemonade-sdk/lemonade-server:latest \
  ./lemond --host 127.0.0.1 --port "$port"
```

- The matching UID allows access to the rootless socket and model files.
- Host networking makes the backend's loopback ports reachable; do not use
  `-p`. Set `port` to a free port if another server is running; the health
  check uses the same port.
- Model files, including resolved symlink targets, must have identical
  absolute paths on the host and in the Lemonade container. Use the same
  bind-mount rule for any additional model directories.

If Docker enforces SELinux labels, add `--security-opt label=disable` to the
outer `docker run`, as recommended by the
[Podman socket documentation](https://docs.podman.io/en/latest/markdown/podman-system-service.1.html#access-the-unix-socket-from-inside-a-container).
This permits access to the state and socket mounts without relabeling them, but
removes SELinux label separation for the Lemonade container. It does not disable
SELinux on the host or change the backend containers' security options. Use
this only for trusted deployments.

If the socket check fails, verify that `podman.socket` is active on the host.

Verify the connection with `docker exec lemonade-server podman-remote info`,
then use the Backend Manager to install a container backend.

When `lemond` itself runs in a container on a bridge network, set
`LEMONADE_PODMAN_HOST=host.docker.internal` and
`LEMONADE_PODMAN_ALLOW_NON_LOOPBACK=1`, and add `host.docker.internal:host-gateway`
to the container's `extra_hosts`. Lemonade resolves that name to the host gateway and
publishes rootless backend ports on that address instead of `127.0.0.1`. Model files
must also have identical absolute paths on the host and in the Lemonade container.

> **Network exposure:** Non-loopback publishing requires
> `LEMONADE_PODMAN_ALLOW_NON_LOOPBACK=1`. It can expose backend endpoints directly,
> bypass Lemonade's API-key boundary, and send plaintext HTTP. Use only on trusted
> networks with appropriate firewall controls, or explicitly accept these risks before
> deploying.

For remote rootless Podman, model mounts use `:ro` without `:z`/`:Z`, and backend
containers use `label=disable` so host-owned or unlabeled model files remain readable.
This weakens SELinux isolation for those backend containers. Deployments that require
SELinux isolation must use a trusted host configuration or explicitly accept the reduced
isolation before deploying.

> **Security note:** Access to the Podman socket permits arbitrary container
> operations as the host user, even when mounted read-only. Only grant it to a
> trusted Lemonade container; never expose the socket over unauthenticated TCP.
> The server above binds to host loopback rather than every network interface.

### Other Docker Methods

#### Docker Compose Setup
Docker Compose makes it easier to manage multi-container applications.
1. Make sure you have Docker Compose installed.
2. Create a `docker-compose.yml` file like this:

```yml
services:
  lemonade:
    image: ghcr.io/lemonade-sdk/lemonade-server:latest
    container_name: lemonade-server
    ports:
      - "13305:13305"
    volumes:
      # Persist downloaded models
      - lemonade-cache:/opt/lemonade/.cache/huggingface
      # Persist llama binaries
      - lemonade-llama:/opt/lemonade/llama
      # Persist backend binaries and runtime cache
      - lemonade-data:/opt/lemonade/.cache/lemonade
      # Persist config.json, jobs.json, recipe_options.json, etc.
      - lemonade-config:/opt/lemonade/.config/lemonade
    restart: unless-stopped
    # For AMD GPU (ROCm) on Linux only, also add:
    # devices:
    #   - /dev/kfd:/dev/kfd
    #   - /dev/dri:/dev/dri
    # group_add:
    #   - video
    #   - render
    # For AMD NPU (FastFlowLM) on Linux, append these items to the same lists
    # (do not repeat the devices:/group_add: keys); see "Docker Run with AMD NPU" above.
    # Under devices:
    #   - /dev/accel/accel0:/dev/accel/accel0
    # Under group_add (skip if it is the same GID as render):
    #   - "<GID from: stat -c %g /dev/accel/accel0>"

volumes:
  lemonade-cache:
  lemonade-llama:
  lemonade-data:
  lemonade-config:
```

> To configure the llama.cpp backend (e.g., CPU instead of auto-detect), create a `config.json` file in the `lemonade-config` volume with:
> ```json
> {
>   "llamacpp": {
>     "backend": "cpu"
>   }
> }
> ```

> You can add more services as needed, or add host devices for the ROCM backend.
> The `devices`/`group_add` block above is only needed for the ROCm backend on
> Linux. If Docker cannot resolve the `render`/`video` group names, replace them
> with the host's numeric group IDs from `getent group render video`.

3. Run the following command in the directory containing your docker-compose.yml:

```bash
docker-compose up -d
```

This will pull the latest image (or the version you specified) from the Lemonade container registry and start the server with your mapped ports.

Once the container is running, verify it’s working:

```bash
curl http://localhost:13305/api/v1/models
```

You should receive a response listing available models.

<br>

# Build Your Own Docker Image
Documentation below shows container based workflows and how to build your own environments if needed.

## Container-based workflows

This repository supports two container-related workflows with different goals:

### Development (Dev Containers)
The `.devcontainer` ([dev container](https://github.com/lemonade-sdk/lemonade/blob/main/docs/dev/getting-started.md#developer-ide-and-build-steps)) configuration is intended for contributors and developers.
It provides a full development environment (tooling, debuggers, source mounted)
and is primarily used with VS Code Dev Containers or GitHub Codespaces.

### Running Lemonade in a container
The Dockerfile and `docker-compose.yml` guide provided here are intended for running
Lemonade as an application in a containerized environment. This uses a
multi-stage build to produce a minimal runtime image, similar in spirit to the
MSI-based distribution, but containerized.

These workflows are complementary and serve different use cases.

## Lemonade C++ Docker Setup
This guide explains how to build and run Lemonade C++ in a Docker container using Docker Compose. The setup includes persistent caching for HuggingFace models.

> If you want to pull or use a specific Lemonade Docker image instead of building your own, check out the instructions in `README.md`

---

### Prerequisites
- Docker >= 24.x
- Docker Compose >= 2.x
- At least 8 GB RAM and 4 CPU cores recommended for small models
- Internet access to download model files from HuggingFace

---

### 1. Docker File
The Dockerfile below uses a **multi-stage build** to compile Lemonade C++ components and produce a clean, lightweight runtime image.

Place the Dockerfile in the parent directory of the repository root when building.

> **Build context note**
>
> This guide assumes the Dockerfile and `docker-compose.yml` live outside the Lemonade repository directory.
> Like below
>```css
>.
>├── docker-compose.yml
>├── Dockerfile
>└── lemonade/
>    ├── src
>    ├── docs
>    ├── .devcontainer
>    └── ...
>```
> If you place them inside the repository,
> update the Dockerfile to use `COPY . /app` instead.

This configuration has been tested with Vulkan, ROCM, and CPU backends and you can modify or extend it to suit your specific deployment needs.

```dockerfile
# ==============================================================
# # 1. Build stage — compile lemonade C++ binaries
# # ============================================================
FROM ubuntu:24.04 AS builder

# Avoid interactive prompts during build
ENV DEBIAN_FRONTEND=noninteractive

# Install build dependencies
RUN apt-get update && apt-get install -y \
    build-essential \
    cmake \
    libssl-dev \
    pkg-config \
    git \
    && rm -rf /var/lib/apt/lists/*

# Copy source code
COPY lemonade /app
WORKDIR /app/

# Build the project
RUN rm -rf build && \
    mkdir -p build && \
    cd build && \
    cmake .. && \
    cmake --build . --config Release -j"$(nproc)"

# Debug: Check build outputs
RUN echo "=== Build directory contents ===" && \
    ls -la build/ && \
    echo "=== Checking for resources ===" && \
    find build/ -name "*.json" -o -name "resources" -type d

# # ============================================================
# # 2. Runtime stage — small, clean image
# # ============================================================
FROM ubuntu:24.04

# vLLM/Triton JIT-compiles native launcher modules at runtime.
RUN apt-get update && apt-get install -y \
    build-essential \
    libcurl4 \
    curl \
    libssl3 \
    zlib1g \
    vulkan-tools \
    libvulkan1 \
    unzip \
    libgomp1 \
    libatomic1 \
    && rm -rf /var/lib/apt/lists/*

# Run as an unprivileged user; lemond never needs root at runtime.
RUN useradd -r -u 10001 -s /usr/sbin/nologin lemonade

# The application directory doubles as the user's HOME so the HuggingFace and
# lemonade caches (both derived from $HOME) resolve to writable, owned paths.
WORKDIR /opt/lemonade
ENV HOME=/opt/lemonade

# Provide a private runtime directory so lemond can use get_runtime_dir()
RUN mkdir -p /run/lemonade && chmod 700 /run/lemonade
ENV XDG_RUNTIME_DIR=/run/lemonade

# Copy built executables and resources from builder
COPY --from=builder /app/build/lemond ./lemond
COPY --from=builder /app/build/lemonade ./lemonade
COPY --from=builder /app/build/resources ./resources

# Make executables executable
RUN chmod +x ./lemond ./lemonade

# Expose the lemond/lemonade binaries on PATH so `docker exec` users can run
# them (e.g. `lemonade list`, `lemonade pull`) without needing the full path.
ENV PATH="/opt/lemonade:${PATH}"

# Create cache directories and hand the whole tree to the unprivileged user.
RUN mkdir -p /opt/lemonade/llama/cpu \
    /opt/lemonade/llama/vulkan \
    /opt/lemonade/.cache/huggingface \
    /opt/lemonade/.cache/lemonade \
    /opt/lemonade/.config/lemonade && \
    chown -R lemonade:lemonade /opt/lemonade /run/lemonade

USER lemonade

# Expose default port
EXPOSE 13305

# Health check
HEALTHCHECK --interval=30s --timeout=10s --start-period=5s --retries=3 \
    CMD curl -f http://localhost:13305/live || exit 1

# Default command: start server in headless mode.
# Binds 0.0.0.0 because Docker port publishing (-p) reaches the container via
# its external interface, not loopback. Restrict exposure by publishing to
# host loopback (-p 127.0.0.1:13305:13305) and/or setting LEMONADE_API_KEY.
CMD ["./lemond", "--host", "0.0.0.0"]
```

### 2. Build the Docker Image

Create below `docker-compose.yml` file within the parent directory of repository root (where Dockerfile is located):

```yml
services:
  lemonade:
    build:
      context: .
      dockerfile: Dockerfile
    container_name: lemonade-server
    ports:
      - "13305:13305"
    volumes:
      # Persist downloaded models
      - lemonade-cache:/opt/lemonade/.cache/huggingface
      # Persist llama binaries
      - lemonade-llama:/opt/lemonade/llama
      # Persist backend binaries and runtime cache
      - lemonade-data:/opt/lemonade/.cache/lemonade
      # Persist config.json, jobs.json, recipe_options.json, etc.
      - lemonade-config:/opt/lemonade/.config/lemonade
    restart: unless-stopped

volumes:
  lemonade-cache:
  lemonade-llama:
  lemonade-data:
  lemonade-config:

```

> To configure the llama.cpp backend (e.g., CPU instead of auto-detect), create a `config.json` file in the `lemonade-config` volume with:
> ```json
> {
>   "llamacpp": {
>     "backend": "cpu"
>   }
> }
> ```

Now run below command within the same directory:

```bash
docker-compose build
```

This will:

- Compile Lemonade C++ (lemond server and lemonade CLI)
- Prepare a runtime image with all dependencies

### 3. Run the Container

Start the container with Docker Compose:

```bash
docker-compose up -d
```

- The API will be exposed on port 13305
- HuggingFace models will be cached in the lemonade-cache volume
- LLaMA binaries are persisted in lemonade-llama volume

Check that the server is running:

```bash
docker logs -f lemonade-server
```

You should see:

```bash
lemonade-server  | Lemonade Server vx.x.x started on port 13305
lemonade-server  | Chat and manage models: http://localhost:13305
```

---

### 4. Access the API

Test the API:
```bash
curl http://localhost:13305/api/v1/models
```

You should get a response with available models.

### 5. Load a Model

You can use the gui on localhost:13305 or below command to load a model (e.g., Qwen 0.6B):

```bash
curl -X POST http://localhost:13305/api/v1/load \
     -H "Content-Type: application/json" \
     -d '{"model_name": "Qwen3-0.6B-GGUF"}'
```

The server will:
- Auto-download the GGUF model from HuggingFace
- Install the backend
- Make the model ready for inference

### 6. Make a Chat Request

Once the model is loaded:

```python
from openai import OpenAI

client = OpenAI(
    base_url="http://localhost:13305/api/v1",
    api_key="lemonade"  # required but unused
)

completion = client.chat.completions.create(
    model="Qwen3-0.6B-GGUF",
    messages=[{"role": "user", "content": "Hello, Lemonade!"}]
)

print(completion.choices[0].message.content)
```

### 7. Stopping the Server

```bash
docker-compose down
```

- Keeps cached models and binaries in Docker volumes
- You can restart anytime with docker-compose up -d

### 8. Troubleshooting

Server not starting: Check logs with:

```bash
docker logs lemonade-server
```

If you want to view the logs on the web UI, you need to expose the websocket port as well:

```bash
docker run -d \
  --name lemonade-server \
  -p 13305:13305 \
  -p 9000:9000 \
  -v lemonade-cache:/opt/lemonade/.cache/huggingface \
  -v lemonade-llama:/opt/lemonade/llama \
  -v lemonade-data:/opt/lemonade/.cache/lemonade \
  -v lemonade-config:/opt/lemonade/.config/lemonade \
  ghcr.io/lemonade-sdk/lemonade-server:latest
```

- Model download fails: Ensure /opt/lemonade/.cache/huggingface volume is writable
- Vulkan errors on CPU-only machine: The server will fallback to CPU backend automatically
