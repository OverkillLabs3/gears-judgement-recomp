#!/usr/bin/env bash
# Makes gpu/files/src/graphics/vulkan/gowj_smaa_spirv.h. Needs glslc and spirv-opt; only after a change of the shader.
set -euo pipefail
cd "$(dirname "$0")/.."; dir=gpu/files/src/graphics/vulkan; tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
{
  echo "// Made by tools/build_smaa_spirv.sh from gowj_smaa.comp and SMAA.hlsl (MIT, see third_party/smaa/LICENSE.txt)."
  for i in 0 1 2; do
    glslc --target-env=vulkan1.1 -fshader-stage=compute -DPASS=$i -I third_party/smaa "$dir/gowj_smaa.comp" -o "$tmp/$i.spv"
    spirv-opt -O --strip-debug "$tmp/$i.spv" -o "$tmp/$i.spv"
    echo "const uint32_t gowj_smaa_$i[] = {"; od -An -v -tx4 "$tmp/$i.spv" | sed 's/ \([0-9a-f]\{8\}\)/0x\1,/g'; echo "};"
  done
} > "$dir/gowj_smaa_spirv.h"
