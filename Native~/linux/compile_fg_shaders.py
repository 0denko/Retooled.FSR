#!/usr/bin/env python3
"""Compiles MIT-licensed AMD FidelityFX FSR 3.1.6 Frame Interpolation and Optical Flow HLSL passes
to Vulkan SPIR-V permutation headers for amd_fidelityfx_framegeneration_vk.so.
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile

# Reuse the SPIR-V binary reflection and header emitter logic from compile_fsr3_shaders.py.
sys.path.insert(0, str(Path(__file__).resolve().parent))
import compile_fsr3_shaders as spv_util  # noqa: E402


FI_OPTIONS = (
    ("FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS", ("FFX_FRAMEINTERPOLATION_OPTION_LOW_RES_MOTION_VECTORS",)),
    ("FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS", ("FFX_FRAMEINTERPOLATION_OPTION_JITTER_MOTION_VECTORS",)),
    ("FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH", ("FFX_FRAMEINTERPOLATION_OPTION_INVERTED_DEPTH",)),
)

# Each pass: (base_name, relevant_option_indices)
FI_PASSES = (
    ("ffx_frameinterpolation_reconstruct_and_dilate_pass", (0, 1, 2)),
    ("ffx_frameinterpolation_setup_pass", ()),
    ("ffx_frameinterpolation_reconstruct_previous_depth_pass", (2,)),
    ("ffx_frameinterpolation_game_motion_vector_field_pass", (0, 1, 2)),
    ("ffx_frameinterpolation_optical_flow_vector_field_pass", ()),
    ("ffx_frameinterpolation_disocclusion_mask_pass", (2,)),
    ("ffx_frameinterpolation_compute_game_vector_field_inpainting_pyramid_pass", ()),
    ("ffx_frameinterpolation_compute_inpainting_pyramid_pass", ()),
    ("ffx_frameinterpolation_pass", ()),
    ("ffx_frameinterpolation_inpainting_pass", ()),
    ("ffx_frameinterpolation_debug_view_pass", ()),
)

OF_OPTIONS = (
    ("FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT", ("FFX_OPTICALFLOW_OPTION_HDR_COLOR_INPUT",)),
)

OF_PASSES = (
    ("ffx_opticalflow_prepare_luma_pass", (0,)),
    ("ffx_opticalflow_compute_luminance_pyramid_pass", ()),
    ("ffx_opticalflow_generate_scd_histogram_pass", ()),
    ("ffx_opticalflow_compute_scd_divergence_pass", ()),
    ("ffx_opticalflow_compute_optical_flow_advanced_pass_v5", ()),
    ("ffx_opticalflow_filter_optical_flow_pass_v5", ()),
    ("ffx_opticalflow_scale_optical_flow_advanced_pass_v5", ()),
)


def compile_one_fg(
    dxc: Path,
    spirv_opt: Path | None,
    shader_path: Path,
    include_dirs: list[Path],
    options_spec: tuple[tuple[str, tuple[str, ...]], ...],
    option_values: tuple[int, ...],
    tmp_dir: Path,
) -> tuple[bytes, dict]:
    key_str = "".join(str(v) for v in option_values)
    out_spv = tmp_dir / f"{shader_path.stem}_{key_str}.spv"

    cmd = [
        str(dxc),
        "-spirv",
        "-fspv-target-env=vulkan1.1",
        "-T",
        "cs_6_2",
        "-E",
        "CS",
        "-HV",
        "2021",
        "-Wno-effects-syntax",
        "-DFFX_GPU=1",
        "-DFFX_HLSL=1",
        "-DFFX_HLSL_SM=62",
        "-DFFX_HALF=0",
        "-fvk-b-shift",
        "0",
        "0",
        "-fvk-t-shift",
        "64",
        "0",
        "-fvk-u-shift",
        "192",
        "0",
        "-fvk-s-shift",
        "320",
        "0",
    ]
    for inc in include_dirs:
        cmd.extend(["-I", str(inc)])
    for (_, macro_names), val in zip(options_spec, option_values):
        for macro in macro_names:
            cmd.append(f"-D{macro}={val}")
    cmd.extend(["-Fo", str(out_spv), str(shader_path)])

    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        raise RuntimeError(f"dxc failed for {shader_path.name} ({key_str}):\n{res.stderr}\n{res.stdout}")

    raw_data = out_spv.read_bytes()
    refl = spv_util.reflect_spirv(raw_data)

    data = raw_data
    if spirv_opt is not None:
        opt_spv = tmp_dir / f"{shader_path.stem}_{key_str}.opt.spv"
        opt_res = subprocess.run(
            [str(spirv_opt), "-Os", "--strip-debug", str(out_spv), "-o", str(opt_spv)],
            capture_output=True,
            text=True,
        )
        if opt_res.returncode == 0 and opt_spv.is_file():
            data = opt_spv.read_bytes()
        opt_spv.unlink(missing_ok=True)

    out_spv.unlink(missing_ok=True)
    return data, refl


def write_primary_header(
    out_dir: Path,
    base_name: str,
    options_spec: tuple[tuple[str, tuple[str, ...]], ...],
    unique_blobs: list[tuple[bytes, dict]],
    indirection: list[int],
) -> None:
    lines: list[str] = [
        "#pragma once",
        "#include <stdint.h>",
        "",
        f"typedef union {base_name}_PermutationKey {{",
        "    struct {",
    ]
    for field_name, _ in options_spec:
        lines.append(f"        uint32_t {field_name} : 1;")
    lines.extend([
        "    };",
        "    uint32_t index;",
        f"}} {base_name}_PermutationKey;",
        "",
        f"typedef struct {base_name}_PermutationInfo {{",
        "    const uint32_t       blobSize;",
        "    const unsigned char* blobData;",
        "    const char*          entryName;",
        "",
        "    const uint32_t  numConstantBuffers;",
        "    const char**    constantBufferNames;",
        "    const uint32_t* constantBufferBindings;",
        "    const uint32_t* constantBufferCounts;",
        "    const uint32_t* constantBufferSpaces;",
        "",
        "    const uint32_t  numSRVTextures;",
        "    const char**    srvTextureNames;",
        "    const uint32_t* srvTextureBindings;",
        "    const uint32_t* srvTextureCounts;",
        "    const uint32_t* srvTextureSpaces;",
        "",
        "    const uint32_t  numUAVTextures;",
        "    const char**    uavTextureNames;",
        "    const uint32_t* uavTextureBindings;",
        "    const uint32_t* uavTextureCounts;",
        "    const uint32_t* uavTextureSpaces;",
        "",
        "    const uint32_t  numSRVBuffers;",
        "    const char**    srvBufferNames;",
        "    const uint32_t* srvBufferBindings;",
        "    const uint32_t* srvBufferCounts;",
        "    const uint32_t* srvBufferSpaces;",
        "",
        "    const uint32_t  numUAVBuffers;",
        "    const char**    uavBufferNames;",
        "    const uint32_t* uavBufferBindings;",
        "    const uint32_t* uavBufferCounts;",
        "    const uint32_t* uavBufferSpaces;",
        "",
        "    const uint32_t  numSamplers;",
        "    const char**    samplerNames;",
        "    const uint32_t* samplerBindings;",
        "    const uint32_t* samplerCounts;",
        "    const uint32_t* samplerSpaces;",
        "",
        "    const uint32_t  numRTAccelerationStructures;",
        "    const char**    rtAccelerationStructureNames;",
        "    const uint32_t* rtAccelerationStructureBindings;",
        "    const uint32_t* rtAccelerationStructureCounts;",
        "    const uint32_t* rtAccelerationStructureSpaces;",
        f"}} {base_name}_PermutationInfo;",
        "",
    ])

    info_entries: list[str] = []
    for idx, (data, refl) in enumerate(unique_blobs):
        blob_prefix = f"g_{base_name}_{idx}"
        lines.append(f"static const unsigned char {blob_prefix}_data[] = {{")
        lines.append(spv_util.format_bytes_array(data))
        lines.append("};")

        cbv_d, cbv_n, cbv_b, cbv_c, cbv_s = spv_util.emit_binding_arrays(blob_prefix, "CBV", refl["cbvs"])
        srvt_d, srvt_n, srvt_b, srvt_c, srvt_s = spv_util.emit_binding_arrays(blob_prefix, "SRVT", refl["srv_textures"])
        uavt_d, uavt_n, uavt_b, uavt_c, uavt_s = spv_util.emit_binding_arrays(blob_prefix, "UAVT", refl["uav_textures"])
        srvb_d, srvb_n, srvb_b, srvb_c, srvb_s = spv_util.emit_binding_arrays(blob_prefix, "SRVB", refl["srv_buffers"])
        uavb_d, uavb_n, uavb_b, uavb_c, uavb_s = spv_util.emit_binding_arrays(blob_prefix, "UAVB", refl["uav_buffers"])
        samp_d, samp_n, samp_b, samp_c, samp_s = spv_util.emit_binding_arrays(blob_prefix, "SAMP", refl["samplers"])
        lines.extend(cbv_d + srvt_d + uavt_d + srvb_d + uavb_d + samp_d)
        lines.append("")

        info_entries.append(
            "    { "
            f'{len(data)}, {blob_prefix}_data, "{refl["entry"]}", '
            f"{len(refl['cbvs'])}, {cbv_n}, {cbv_b}, {cbv_c}, {cbv_s}, "
            f"{len(refl['srv_textures'])}, {srvt_n}, {srvt_b}, {srvt_c}, {srvt_s}, "
            f"{len(refl['uav_textures'])}, {uavt_n}, {uavt_b}, {uavt_c}, {uavt_s}, "
            f"{len(refl['srv_buffers'])}, {srvb_n}, {srvb_b}, {srvb_c}, {srvb_s}, "
            f"{len(refl['uav_buffers'])}, {uavb_n}, {uavb_b}, {uavb_c}, {uavb_s}, "
            f"{len(refl['samplers'])}, {samp_n}, {samp_b}, {samp_c}, {samp_s}, "
            "0, nullptr, nullptr, nullptr, nullptr },"
        )

    lines.append(f"static const int32_t g_{base_name}_IndirectionTable[] = {{")
    for offset in range(0, len(indirection), 16):
        lines.append("    " + ", ".join(str(v) for v in indirection[offset : offset + 16]) + ",")
    lines.append("};")
    lines.append("")
    lines.append(f"static const {base_name}_PermutationInfo g_{base_name}_PermutationInfo[] = {{")
    lines.extend(info_entries)
    lines.append("};")
    lines.append("")

    (out_dir / f"{base_name}_permutations.h").write_text("\n".join(lines), encoding="utf-8")


def build_group(
    dxc: Path,
    spirv_opt: Path | None,
    shaders_dir: Path,
    include_dirs: list[Path],
    passes: tuple[tuple[str, tuple[int, ...]], ...],
    options_spec: tuple[tuple[str, tuple[str, ...]], ...],
    out_dir: Path,
    executor: ThreadPoolExecutor,
    tmp_dir: Path,
) -> tuple[int, int]:
    total_unique = 0
    total_bytes = 0
    num_options = len(options_spec)

    for base_name, relevant_bits in passes:
        shader_path = shaders_dir / f"{base_name}.hlsl"
        if not shader_path.is_file():
            raise FileNotFoundError(f"Missing shader: {shader_path}")

        combos = 1 << len(relevant_bits)
        futures = {}
        for mask in range(combos):
            values = [0] * num_options
            for bit_pos, opt_idx in enumerate(relevant_bits):
                values[opt_idx] = (mask >> bit_pos) & 1
            futures[mask] = executor.submit(
                compile_one_fg, dxc, spirv_opt, shader_path, include_dirs, options_spec, tuple(values), tmp_dir
            )

        unique_blobs: list[tuple[bytes, dict]] = []
        hash_to_index: dict[bytes, int] = {}
        mask_to_index: dict[int, int] = {}
        for mask in range(combos):
            data, refl = futures[mask].result()
            digest = hashlib.sha256(data).digest()
            idx = hash_to_index.get(digest)
            if idx is None:
                idx = len(unique_blobs)
                hash_to_index[digest] = idx
                unique_blobs.append((data, refl))
            mask_to_index[mask] = idx

        indirection = []
        for key in range(1 << num_options):
            mask = 0
            for bit_pos, opt_idx in enumerate(relevant_bits):
                if (key >> opt_idx) & 1:
                    mask |= 1 << bit_pos
            indirection.append(mask_to_index[mask])

        write_primary_header(out_dir, base_name, options_spec, unique_blobs, indirection)
        spv_util.write_alias_header(out_dir, base_name, "_wave64", "")
        spv_util.write_alias_header(out_dir, base_name, "_16bit", "")
        spv_util.write_alias_header(out_dir, base_name, "_wave64_16bit", "")

        total_unique += len(unique_blobs)
        total_bytes += sum(len(b[0]) for b in unique_blobs)

    return total_unique, total_bytes


def main() -> int:
    parser = argparse.ArgumentParser(description="Compile MIT FSR 3.1.6 Frame Generation + Optical Flow shaders")
    parser.add_argument("--sdk-dir", required=True, type=Path, help="Path to Kits/FidelityFX directory")
    parser.add_argument("--dxc", required=True, type=Path, help="Path to Linux dxc binary")
    parser.add_argument("--spirv-opt", type=Path, default=None, help="Optional path to spirv-opt")
    parser.add_argument("--out-dir", required=True, type=Path, help="Output directory for generated headers")
    parser.add_argument("--jobs", type=int, default=os.cpu_count() or 4, help="Parallel dxc jobs")
    args = parser.parse_args()

    spirv_opt = args.spirv_opt
    if spirv_opt is None:
        found = shutil.which("spirv-opt")
        if found:
            spirv_opt = Path(found)

    sdk_dir = args.sdk_dir.resolve()
    shaders_dir = sdk_dir / "framegeneration" / "fsr3" / "internal" / "shaders"
    include_dirs = [
        sdk_dir / "framegeneration" / "fsr3" / "include" / "gpu",
        sdk_dir / "upscalers" / "fsr3" / "include" / "gpu",
        sdk_dir / "api" / "internal" / "gpu",
    ]
    args.out_dir.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="fsr3_fg_spv_") as tmp_name:
        tmp_dir = Path(tmp_name)
        with ThreadPoolExecutor(max_workers=args.jobs) as executor:
            u1, b1 = build_group(
                args.dxc, spirv_opt, shaders_dir, include_dirs, FI_PASSES, FI_OPTIONS, args.out_dir, executor, tmp_dir
            )
            u2, b2 = build_group(
                args.dxc, spirv_opt, shaders_dir, include_dirs, OF_PASSES, OF_OPTIONS, args.out_dir, executor, tmp_dir
            )

    opt_note = f" (optimized with {spirv_opt.name})" if spirv_opt else ""
    print(
        f"Generated FSR 3.1.6 FrameGen + OpticalFlow SPIR-V headers in {args.out_dir}: "
        f"{u1 + u2} unique blobs, {(b1 + b2) / 1024.0:.1f} KiB total{opt_note}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
