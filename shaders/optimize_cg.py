#!/usr/bin/env python3
"""
Optimize lswtcs-vita Cg shaders for PlayStation Vita (PowerVR SGX543MP4+ / USSE2).

Optimizations applied:
- Vertex shaders (sce_vp_psp2):
  Remove unused constant `float out gl_PointSize : PSIZE` / `gl_PointSize = 1.0f;`
  outputs to save Parameter Buffer bandwidth on SGX543.
- Fragment shaders (sce_fp_psp2):
  Kept at full FP32 source precision to avoid half-precision NaN/Inf overflow in
  world-space `dot()`/`inversesqrt()`/`pow()` (which caused black hub ground).
  Runtime `SceShaccCg` fastprecision (`SHARK_OPT_FAST + SHARK_ENABLE`) handles
  hardware-safe FP16 promotion automatically.

Idempotent: safe to run multiple times.
"""

import glob
import os
import re
import sys


def optimize_vertex_shader(src: str) -> str:
    if "// optimized_vp_sgx543" in src:
        return src

    ps_assignments = re.findall(r'gl_PointSize\s*=.*', src)
    can_strip_psize = len(ps_assignments) == 1 and "1.0f" in ps_assignments[0]

    lines = src.splitlines()
    out = []
    for line in lines:
        if line.strip() == "// profile sce_vp_psp2":
            out.append(line)
            out.append("// optimized_vp_sgx543")
            continue

        if can_strip_psize:
            if "gl_PointSize : PSIZE" in line:
                if out and out[-1].rstrip().endswith(","):
                    out[-1] = out[-1].rstrip()[:-1]
                continue
            if line.strip() == "gl_PointSize = 1.0f;":
                continue

        out.append(line)

    return "\n".join(out) + "\n"


def main():
    base_dir = os.path.dirname(os.path.abspath(__file__))
    cg_glob = os.path.join(base_dir, "cg", "*", "*.cg")
    files = sorted(glob.glob(cg_glob))
    if not files:
        print(f"No .cg files found matching {cg_glob}", file=sys.stderr)
        sys.exit(1)

    vp_count = 0
    changed = 0

    for path in files:
        with open(path, "r", encoding="utf-8") as f:
            orig = f.read()

        if "// profile sce_vp_psp2" in orig:
            opt = optimize_vertex_shader(orig)
            vp_count += 1
            if opt != orig:
                with open(path, "w", encoding="utf-8", newline="\n") as f:
                    f.write(opt)
                changed += 1

    print(f"Processed {len(files)} shaders (VP: {vp_count}), updated: {changed}")


if __name__ == "__main__":
    main()
