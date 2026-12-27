#!/usr/bin/env bash
set -e

python3 ./optimize_cg.py

for glsl_file in glsl/*/*.glsl
do
  xxh=$(basename "$glsl_file")
  xxh=${xxh%.*}
  dir=${xxh:0:1}
  profile=$(sed -En 's/\/\/ profile (sce_[fv]p_psp2)/\1/p' "cg/$dir/$xxh.cg")

  printf "\033[0;31m - Compiling %s cg/%s/%s.cg\033[0m\n" "$profile" "$dir" "$xxh"
  mkdir -p "gxp/$dir"
  wine ./psp2cgc.exe -profile "$profile" "cg/$dir/$xxh.cg" -cache -W4 -Wperf -fastprecision -fastmath -O4 -o "gxp/$dir/$xxh.gxp"
done

python3 ./pack_gxp.py ./shaders.pack
