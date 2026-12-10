"""Adapt Lemonade's shared checkpoints to the installed Strata release."""

import argparse
import importlib.util
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys

QWEN4_EXTRA_GGUF_BACKENDS = {
    "UD-IQ2_M": ("cuda", "rocm"),
    "UD-IQ2_S": ("cuda", "rocm"),
    "UD-IQ3_S": ("cuda", "rocm"),
    "UD-IQ4_NL": ("cuda", "rocm", "sycl"),
    "UD-Q2_K_XL": ("cuda", "rocm"),
    "UD-Q3_K_XL": ("cuda", "rocm", "sycl"),
    "UD-Q4_K_M": ("cuda", "rocm", "sycl"),
    "UD-Q4_K_S": ("cuda", "rocm", "sycl"),
    "UD-Q5_K_M": ("cuda", "rocm", "sycl"),
    "UD-Q5_K_S": ("cuda", "rocm", "sycl"),
    "UD-Q6_K": ("cuda", "rocm", "sycl"),
    "Q8_0": ("cuda", "rocm", "sycl"),
}
QWEN4_GGUF_MTP_RUNTIME_FILES = (
    "dense.bin",
    "dense.txt",
    "experts.bin",
    "draft_vocab.bin",
)


def qwen4_gguf_mtp_runtime_complete(runtime):
    return runtime is not None and all(
        (runtime / name).is_file() and (runtime / name).stat().st_size > 0
        for name in QWEN4_GGUF_MTP_RUNTIME_FILES
    )


def qwen4_gguf_mtp_runtime_path(setup, qwen4_family, folder, build, source):
    embedded = (
        build is not None
        and hasattr(qwen4_family, "gguf_mtp_in_file")
        and qwen4_family.gguf_mtp_in_file(build)
        and hasattr(setup, "qwen4_gguf_file_mtp_rt")
    )
    if embedded:
        runtime = setup.qwen4_gguf_file_mtp_rt(
            folder, build, Path(source) if source is not None else folder
        )
        return (Path(runtime) if runtime is not None else None), True
    return folder / qwen4_family.GGUF_MTP_RT, False


def load_setup(control):
    os.environ["STRATA_CONTROL_INSTALL"] = "1"
    os.environ["STRATA_INSTALL_DIR"] = str(control.parent / "preparation")
    sys.path.insert(0, str(control))
    spec = importlib.util.spec_from_file_location(
        "lemonade_strata_setup", control / "setup.py"
    )
    module = importlib.util.module_from_spec(spec)
    sys.modules[spec.name] = module
    spec.loader.exec_module(module)
    return module


def run_tool(control, name, *args):
    subprocess.run(
        [sys.executable, "-E", "-s", str(control / name), *map(str, args)], check=True
    )


def ple_shard(control, files):
    sys.path.insert(0, str(control / "tools"))
    from gguf_reader import GGUFFile

    for path in files:
        if any(
            tensor.name == "per_layer_token_embd.weight"
            for tensor in GGUFFile(path).tensors
        ):
            return path
    raise ValueError(f"No per_layer_token_embd.weight tensor in {files[0]}'s shards")


def prepare_mtp(setup, control, cache, offline=False, metal=False):
    runtime = cache / "rt"
    marker = cache / ".lemonade-ready"
    gguf = cache / "mtp-q2_0.gguf"
    files = (
        ("draft_vocab.bin",)
        if metal
        else ("dense.bin", "dense.txt", "experts.bin", "draft_vocab.bin")
    )
    if (
        not marker.is_file()
        or (metal and (not gguf.is_file() or gguf.stat().st_size == 0))
        or not all(
            (runtime / name).is_file() and (runtime / name).stat().st_size > 0
            for name in files
        )
    ):
        if offline:
            raise RuntimeError(
                "Strata MTP is not prepared while offline; prepare it online first or use --mtp off"
            )
        cache.mkdir(parents=True, exist_ok=True)
        print(
            "Preparing the shared Strata MTP draft layer (about 5.2 GB to download).",
            flush=True,
        )
        if not gguf.is_file() or gguf.stat().st_size == 0:
            if setup.fetch_mtp(cache, os.environ.copy()) is False:
                raise RuntimeError("Strata MTP draft layer could not be downloaded")
            run_tool(
                control,
                "tools/mtp_pack.py",
                "--src",
                cache,
                "--experts",
                "q2_0",
                "--out",
                gguf,
            )
        if not gguf.is_file() or gguf.stat().st_size == 0:
            raise RuntimeError("Strata MTP preparation did not produce its GGUF layer")
        if metal:
            runtime.mkdir(parents=True, exist_ok=True)
        else:
            run_tool(control, "tools/mtp_rt.py", "--gguf", gguf, "--out", runtime)
        setup.refresh_draft_vocab(runtime)
        if not all(
            (runtime / name).is_file() and (runtime / name).stat().st_size > 0
            for name in files
        ):
            raise RuntimeError(
                "Strata MTP preparation did not produce all runtime files"
            )
        marker.touch()
    return runtime


def parse_drafting_options(extra):
    parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    parser.add_argument("--mtp", default="auto")
    parser.add_argument("--spec", type=int, default=4)
    return parser.parse_known_args(extra)


def prepare_drafting(setup, control, request, cfg, args, extra, family):
    from strata_control import drafting, drafting_fetch

    mode = request.get("drafting", "auto")
    if mode == "dflash2" and cfg["backend"] in ("hip", "rocm"):
        raise ValueError("DFlash2 is not supported on HIP")
    options, remaining = parse_drafting_options(extra)
    if options.mtp == "off" or options.spec <= 0:
        mode = "off"
    elif options.mtp != "auto":
        args += ["--mtp", options.mtp]
        cfg["drafting"] = "mtp"
        return remaining + (["--spec", str(options.spec)] if "--spec" in extra else [])
    backend, archs = drafting.hardware_for(cfg["backend"])
    name = cfg["model_name"]
    wanted = drafting.choice_of(
        mode, model_name=name, family=family, backend=backend, archs=archs, args=args
    )
    blocked = drafting.blocked_by(
        extra, slots=request["parallel"], named=mode == "dflash2", backend=backend
    )
    if mode == "dflash2" and (wanted != "dflash2" or blocked):
        raise ValueError("DFlash2 is not supported for this model/backend/parallelism")
    cfg["drafting"] = mode
    if wanted == "off":
        return remaining + (["--spec", str(options.spec)] if "--spec" in extra else [])
    if wanted == "dflash2" and not blocked:
        data = drafting.data_dir_of(args)
        if data is None:
            raise RuntimeError("Cannot locate the Strata drafter cache")
        if request["offline"] and not drafting.drafter_ready(data, name, backend):
            raise RuntimeError(
                "Strata DFlash2 is not prepared while offline; "
                "prepare it online first or select off"
            )
        if not request["offline"]:
            drafter = drafting_fetch.ensure_for(
                data,
                model_name=name,
                backend=backend,
                archs=archs,
                args=args,
                feed="https://github.com/Niko1221/Strata/releases/download/"
                + request["version"]
                + "/strata-feed.json",
            )
            if drafter is None:
                raise RuntimeError("Strata DFlash2 drafter could not be downloaded")
        if drafting.provide_vocab(data) is None:
            raise RuntimeError("Strata DFlash2 draft vocabulary is missing")
    else:
        args += [
            "--mtp",
            str(
                prepare_mtp(
                    setup,
                    control,
                    Path(request["mtp_cache"]),
                    offline=request["offline"],
                    metal=backend == "metal",
                )
            ),
        ]
    return remaining + (["--spec", str(options.spec)] if "--spec" in extra else [])


def prepare_inkling_drafting(cfg, cache, offline):
    from serve import inkling_kind
    from serve.server import child_env
    from strata_control import atomic, inkling_probe

    record = cache / "drafting.json"
    if record.is_file():
        cfg["drafting_probe"] = json.loads(record.read_text(encoding="utf-8"))
    if inkling_kind.needs_drafting_probe(cfg):
        print(
            "Measuring Inkling drafting speed for this setup (two short runs).",
            flush=True,
        )
        inkling_probe.probe_run_config(
            cfg,
            cfg["exe"],
            inkling_kind.engine_args(cfg, cfg["exe"], announce=False),
            env=child_env(cfg, offline=offline),
            cwd=cfg["cwd"],
        )
        atomic.write_text(record, json.dumps(cfg["drafting_probe"]) + "\n")
    print(inkling_probe.note(cfg), flush=True)


def prepare_qwen4_gguf_mtp(setup, qwen4_family, folder, build=None, source=None):
    runtime, embedded = qwen4_gguf_mtp_runtime_path(
        setup, qwen4_family, folder, build, source
    )
    if runtime is None:
        return None
    if qwen4_gguf_mtp_runtime_complete(runtime):
        return runtime
    if embedded:
        return None

    tools = [Path(setup.ROOT) / name for name in qwen4_family.GGUF_MTP_CHAIN]
    missing = next((tool for tool in tools if not tool.is_file()), None)
    if missing is not None:
        print(
            f"Qwen4 GGUF MTP is unavailable; missing preparation tool: {missing.name}.",
            flush=True,
        )
        return None

    work = folder / qwen4_family.GGUF_MTP_WORKDIR
    packed = work / qwen4_family.GGUF_MTP_PACKED
    staging = runtime.with_name(runtime.name + ".staging")
    repo = (
        f"https://huggingface.co/{qwen4_family.MTP_REPO}/resolve/"
        f"{qwen4_family.HF_REVISION}/"
    )
    commands = (
        [
            sys.executable,
            str(tools[0]),
            "fetch",
            "--out",
            str(work),
            "--repo",
            repo,
        ],
        [
            sys.executable,
            str(tools[1]),
            "--src",
            str(work),
            "--experts",
            "q8_0",
            "--out",
            str(packed),
        ],
        [
            sys.executable,
            str(tools[2]),
            "--gguf",
            str(packed),
            "--out",
            str(runtime),
        ],
    )
    try:
        shutil.rmtree(staging, ignore_errors=True)
        work.mkdir(parents=True, exist_ok=True)
        for description, command in zip(
            (
                "fetching the Qwen4 GGUF draft-layer tensors",
                "packing the Qwen4 GGUF draft layer",
                "building the Qwen4 GGUF draft runtime",
            ),
            commands,
        ):
            if Path(command[command.index("--out") + 1]) == runtime:
                command[command.index("--out") + 1] = str(staging)
            print(f"  {description} ...", flush=True)
            setup.run(command)
        setup.refresh_draft_vocab(staging)
    except (
        setup.acquisition.AcquisitionRefused,
        SystemExit,
        subprocess.SubprocessError,
        OSError,
    ) as error:
        shutil.rmtree(staging, ignore_errors=True)
        print(f"Qwen4 GGUF MTP preparation failed: {error}", flush=True)
        return None

    if not qwen4_gguf_mtp_runtime_complete(staging):
        shutil.rmtree(staging, ignore_errors=True)
        print("Qwen4 GGUF MTP preparation produced an incomplete runtime.", flush=True)
        return None
    if runtime.exists():
        shutil.rmtree(runtime, ignore_errors=True)
    os.replace(staging, runtime)
    shutil.rmtree(work, ignore_errors=True)
    return runtime


def prepare(setup, control, request):
    selection = request["selection"]
    family, model = selection["family"], selection["model"]
    backend, context = request["backend"], request["context"]
    if (
        family not in setup.FAMILIES
        and family not in setup.OWN_PATH_FAMILIES
        and family not in ("hy4", "inkling", "ling32", "qwen4")
    ):
        raise ValueError(f"Unsupported Qwen engine family: {family}")
    if backend not in selection["backends"]:
        raise ValueError(f"{family}/{model} does not support {backend}")
    if request.get("drafting") == "dflash2" and backend in ("hip", "rocm"):
        raise ValueError("DFlash2 is not supported on HIP")
    paths = {key: Path(value) for key, value in request["paths"].items()}
    extra = [
        part
        for arg in request["args"]
        for part in (arg.split("=", 1) if arg.startswith("--") else [arg])
    ]
    source, output = paths["main"], Path(request["output"])
    pack = Path(request["cache"])
    pack.mkdir(parents=True, exist_ok=True)
    marker = pack / ".lemonade-ready"
    cfg = {
        "exe": request["executable"],
        "cwd": str(control),
        "model_name": request["name"],
        "log": str(output / "engine.log"),
        "lib_dirs": [
            str(Path(request["executable"]).parent),
            str(Path(request["executable"]).parent / "rocm" / "bin"),
        ],
        "backend": {"rocm": "hip"}.get(backend, backend),
        "parallel": request["parallel"],
        "drafting": request.get("drafting", "auto"),
    }
    if family == "inkling" and "dflash2" in paths:
        cfg["env"] = {"STRATA_INK_DFLASH2": str(paths["dflash2"])}
    if family == "qwen4":
        from strata_control import qwen4_family

        model_format = selection.get("format", "ready")
        if model_format == "gguf":
            build = selection["model"]
            mtp_build = build
            if build not in qwen4_family.GGUF_BUILDS:
                if backend not in QWEN4_EXTRA_GGUF_BACKENDS.get(build, ()):
                    raise ValueError(
                        f"Unsupported Strata Qwen4 GGUF build for {backend}: {build}"
                    )
                print(f"Using experimental Qwen4 GGUF build: {build}", flush=True)
                # Control uses this name to select the GGUF engine and MTP flags.
                build = "UD-Q4_K_XL"
        elif model_format == "ready":
            build = qwen4_family.build_of_file(source)
            if build is None:
                raise ValueError(f"Unsupported Strata Qwen4 model: {source.name}")
            mtp_build = build
        else:
            raise ValueError(f"Unsupported Strata Qwen4 format: {model_format}")
        tokenizer_raw = pack / (qwen4_family.TOKENIZER_DIR + "-hf")
        tokenizer_raw.mkdir(parents=True, exist_ok=True)
        tokenizer_roles = {
            "tokenizer_json": qwen4_family.TOKENIZER_FILE,
            "tokenizer_config": "tokenizer_config.json",
            "chat_template": qwen4_family.CHAT_TEMPLATE_FILE,
            "generation_config": "generation_config.json",
        }
        if model_format == "gguf":
            if "shard_2" not in paths:
                raise ValueError("Strata Qwen4 GGUF is missing its second model shard")
            trunk = setup.qwen4_gguf_prepare(pack, source, pack, build)
            tokenizer = pack / "tokenizer"
            if (
                not (tokenizer / "vocab.json").is_file()
                or not (tokenizer / qwen4_family.CHAT_TEMPLATE_FILE).is_file()
            ):
                for role, filename in tokenizer_roles.items():
                    if role not in paths:
                        raise ValueError(
                            f"Strata Qwen4 model is missing the {role} checkpoint"
                        )
                    shutil.copyfile(paths[role], tokenizer_raw / filename)
                tokenizer = setup.qwen4_tokenizer_dir(
                    trunk, tokenizer, Path(request["executable"]), data=pack
                )
                if tokenizer is None:
                    raise RuntimeError("Strata Qwen4 tokenizer could not be prepared")
        else:
            for role, filename in tokenizer_roles.items():
                if role not in paths:
                    raise ValueError(
                        f"Strata Qwen4 model is missing the {role} checkpoint"
                    )
                shutil.copyfile(paths[role], tokenizer_raw / filename)
            tokenizer = setup.qwen4_tokenizer_dir(
                source, pack / "tokenizer", Path(request["executable"]), data=pack
            )
            if tokenizer is None:
                raise RuntimeError("Strata Qwen4 tokenizer could not be prepared")
        cfg.update(
            arch=qwen4_family.ARCH,
            tokenizer=str(tokenizer),
            model_name=qwen4_family.model_key(build),
            aliases=[request["name"]],
            drafting="off",
            qwen4_mtp_mode="off",
        )
        drafting = request.get("drafting", "auto")
        drafting_options, _ = parse_drafting_options(extra)
        if drafting_options.mtp == "off" or drafting_options.spec <= 0:
            drafting = "off"
        if model_format == "gguf":
            profile = pack / qwen4_family.GGUF_PROFILE_FILE
            if not profile.is_file():
                qwen4_family.write_uniform_profile(profile)
            args = qwen4_family.gguf_engine_args(
                trunk,
                paths["shard_2"],
                pack=pack,
                profile=profile,
                ctx=context,
                backend={"rocm": "hip"}.get(backend, backend),
            )
            if drafting != "off":
                if request.get("offline"):
                    mtp_runtime, _ = qwen4_gguf_mtp_runtime_path(
                        setup, qwen4_family, pack, mtp_build, source
                    )
                    if not qwen4_gguf_mtp_runtime_complete(mtp_runtime):
                        if drafting == "mtp":
                            raise RuntimeError(
                                "Strata Qwen4 GGUF MTP is not prepared while offline; "
                                "prepare it online first or use --mtp off"
                            )
                        print(
                            "Qwen4 GGUF MTP is not prepared while offline; starting without MTP.",
                            flush=True,
                        )
                        mtp_runtime = None
                else:
                    mtp_runtime = prepare_qwen4_gguf_mtp(
                        setup, qwen4_family, pack, mtp_build, source
                    )
                    if mtp_runtime is None and drafting == "mtp":
                        raise RuntimeError(
                            "Strata Qwen4 GGUF MTP was requested but could not be prepared"
                        )
                if mtp_runtime is not None:
                    cfg[qwen4_family.MTP_CONFIG_KEY] = str(mtp_runtime)
                    cfg[qwen4_family.MTP_MODE_KEY] = (
                        "on" if drafting == "mtp" else "auto"
                    )
        else:
            args = qwen4_family.engine_args(
                source,
                ple=paths["ple"],
                ctx=context,
                backend={"rocm": "hip"}.get(backend, backend),
            )
            if "vision" in paths:
                args += ["--vision", str(paths["vision"])]
            if "mtp" in paths and drafting != "off":
                cfg[qwen4_family.MTP_CONFIG_KEY] = str(paths["mtp"])
                cfg[qwen4_family.MTP_MODE_KEY] = "on" if drafting == "mtp" else "auto"
            elif drafting == "mtp":
                raise ValueError(
                    "Strata Qwen4 MTP was requested but its checkpoint is missing"
                )
        if drafting == "dflash2":
            extra = prepare_drafting(
                setup,
                control,
                request,
                cfg,
                args,
                extra,
                family,
            )
    elif family == "ling32":
        from strata_control import ling32_family

        joined = pack / "Ling-3.2-Air-SQ-96.strata"
        parts = [source]
        parts += [Path(paths[key]) for key in sorted(paths) if key.startswith("shard_")]
        if len(parts) > 1:

            def part_metadata():
                return [
                    {
                        "path": str(part.resolve()),
                        "size": part.stat().st_size,
                        "mtime_ns": part.stat().st_mtime_ns,
                    }
                    for part in parts
                ]

            metadata = part_metadata()
            marker = joined.with_name(joined.name + ".parts.json")
            saved_metadata = None
            if marker.is_file():
                try:
                    saved_metadata = json.loads(marker.read_text(encoding="utf-8"))
                except json.JSONDecodeError:
                    print("Ignoring invalid Ling32 join metadata.", flush=True)
            joined_matches = (
                joined.is_file()
                and joined.stat().st_size == sum(part["size"] for part in metadata)
                and saved_metadata == metadata
            )
            if not joined_matches:
                required_bytes = sum(part["size"] for part in metadata)
                free_bytes = shutil.disk_usage(joined.parent).free
                if free_bytes < required_bytes:
                    raise RuntimeError(
                        f"Not enough free space to join Ling32 parts: "
                        f"need {required_bytes} bytes, only {free_bytes} available"
                    )
                marker.unlink(missing_ok=True)
                ling32_family.join_parts(parts, joined, keep_parts=True)
                if (
                    not joined.is_file()
                    or joined.stat().st_size != sum(part["size"] for part in metadata)
                    or part_metadata() != metadata
                ):
                    raise RuntimeError("Strata Ling32 checkpoint join is incomplete")
                marker.write_text(json.dumps(metadata), encoding="utf-8")
        elif source != joined:
            joined = source
        tokenizer = setup.ling32_tokenizer_dir(
            joined, pack / "tokenizer", Path(request["executable"])
        )
        if tokenizer is None:
            raise RuntimeError("Strata Ling-3.2-Air tokenizer could not be exported")
        args = ["--model", str(joined), "--ctx", str(context)]
        if "vision" in paths:
            args += ["--vision", str(paths["vision"])]
        if cfg["drafting"] != "off" and "mtp" in paths:
            cfg["ling32_mtp"] = str(paths["mtp"])
            cfg["ling32_mtp_mode"] = "auto"
        cfg.update(
            arch="ling32",
            tokenizer=str(tokenizer),
            thinking="off",
        )
    elif family in ("hy4", "inkling"):
        sys.path.insert(0, str(control / "tools"))
        tokenizer = pack / "tokenizer"
        if family == "hy4":
            tokenizer = setup.hy4_tokenizer_dir(
                source, tokenizer, Path(request["executable"])
            )
            if tokenizer is None:
                raise RuntimeError("Strata Hy4-Flash tokenizer could not be extracted")
            args = ["--native", str(source), "--engram", str(paths["engram"])]
            cfg["arch"] = "hy4flash"
        else:
            import inkling_tokenizer

            inkling_tokenizer.convert_files(
                paths["tokenizer"], paths["chat_template"], tokenizer
            )
            args = ["--native", str(source)]
            cfg["arch"] = "inkling2_loop"
        if "vision" in paths:
            args += ["--vision", str(paths["vision"])]
        args += ["--max-context", str(context)]
        if cfg["drafting"] == "off":
            args += ["--draft", "off"]
        cfg["tokenizer"] = str(tokenizer)
    elif family in setup.OWN_PATH_FAMILIES:
        if not marker.is_file() or not (pack / "tokenizer" / "vocab.json").is_file():
            run_tool(
                control, "tools/strata_tokenizer.py", "--gguf", source, "--out", pack
            )
            marker.touch()
        cfg.update(
            arch=setup.OWN_PATH_FAMILIES[family]["arch"],
            tokenizer=str(pack / "tokenizer"),
        )
        args = [
            "--native",
            str(source),
            "--max-context",
            str(context),
            "--prefill",
            "auto",
            "--mtp",
            "2",
        ]
    else:
        definition = setup.FAMILIES[family]
        if model not in setup.MODELS:
            if "preparation" not in selection:
                raise ValueError(f"No Strata preparation sizing for {family}/{model}")
            setup.MODELS[model] = selection["preparation"]
        cfg["model_name"] = f"{definition['name']}-{model.lower()}"
        cfg["aliases"] = [request["name"]]
        shards = [source]
        if not definition.get("ready"):
            shards += [
                paths[f"shard_{i}"]
                for i in range(2, setup.model_shards(definition, model) + 1)
            ]
        if definition.get("ready"):
            pack = source
            args = [
                "--pack",
                str(pack),
                "--native",
                str(paths["dense"]),
                "--native-dense-gguf",
                str(paths["dense"]),
                "--ple-gguf",
                str(paths["ple"]),
                "--embd-gguf",
                str(paths["embd"]),
            ]
        else:
            ple = ple_shard(control, shards)
            native = pack / "model-metal.gguf" if backend == "metal" else source
            if backend == "metal" and not native.is_file():
                run_tool(
                    control,
                    "metal/tools/metal_repack.py",
                    "--shard1",
                    source,
                    "--out",
                    native,
                    "--verify",
                )
            if (
                not marker.is_file()
                or not (pack / "tokenizer" / "vocab.json").is_file()
            ):
                run_tool(
                    control,
                    "tools/iq_pack.py",
                    "--gguf",
                    native,
                    "--out",
                    pack,
                    *definition.get("pack_args", []),
                )
                marker.touch()
            args = ["--pack", str(pack), "--native", str(native)]
            if backend == "metal":
                args += ["--native-dense-gguf", str(native)]
            if len(shards) <= 2 or backend == "metal":
                args += ["--ple-gguf", str(ple)]
        cfg["tokenizer"] = str(pack / "tokenizer")
        args += [
            "--expert-profile",
            str(control / "data" / definition.get("profile", "expert-profile.bin")),
            "--expert-cache",
            "64" if backend == "metal" else "auto",
            "--prefill",
            "auto",
            "--spec",
            "2" if backend == "metal" else "4",
            "--max-context",
            str(context),
        ]
        if backend == "metal":
            args += ["--suffix-draft", "0", "--mmap-experts"]
            cfg["env"] = {"STRATA_METAL_STREAM": "1"}
        else:
            args += ["--spec-min-p", "0.5"]
        amd_gpus = [gpu for gpu in request.get("amd_gpu", []) if gpu.get("available")]
        expert_modes = {
            "--mmap-experts",
            "--resident-experts",
            "--resident-cpu-experts",
            "--resident-budget-gib",
            "--ram-experts-gb",
            "--ssd-experts",
            "--shared-expert-arena",
        }
        if (
            backend == "rocm"
            and amd_gpus
            and all(gpu.get("integrated", False) for gpu in amd_gpus)
            and not expert_modes.intersection(extra)
        ):
            args += ["--mmap-experts"]
        if backend != "metal":
            parser = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
            parser.add_argument("--kv", default="int8" if context > 8192 else "fp16")
            kv, _ = parser.parse_known_args(extra)
            args += ["--kv", kv.kv]
            if setup.kv_streaming_wanted(model, context, kv.kv, setup.ram_gb()):
                args += ["--kv-resident", "32768"]
        if backend == "sycl":
            from strata_cli.launch.adopt import intel_driver

            args += (
                ["--ple-io", "ram"]
                if intel_driver() == "i915"
                else ["--stream-experts"]
            )
            args += ["--vram-reserve-mib", "1024" if context <= 32768 else "2048"]
        extra = prepare_drafting(setup, control, request, cfg, args, extra, family)
    if "--chunk" in extra and "--prefill" in args:
        index = args.index("--prefill")
        del args[index : index + 2]
    cfg.update(args=args, user_args=extra)
    if family == "inkling" and cfg["drafting"] == "auto":
        prepare_inkling_drafting(cfg, pack, request["offline"])
    Path(request["config"]).write_text(
        json.dumps(cfg, indent=2) + "\n", encoding="utf-8"
    )


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--control", type=Path, required=True)
    parser.add_argument("--request", type=Path, required=True)
    options = parser.parse_args()
    control = options.control.resolve()
    prepare(
        load_setup(control),
        control,
        json.loads(options.request.read_text(encoding="utf-8")),
    )


if __name__ == "__main__":
    main()
