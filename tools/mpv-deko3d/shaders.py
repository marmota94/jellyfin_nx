from pathlib import Path
import subprocess
import sys

out = Path(sys.argv[1])
out.mkdir(parents=True, exist_ok=True)
parts = ["// Generated from source/shaders/video.{vert,frag}.\n#pragma once\n"]
for name, stage, define in (("vert", "vert", None), ("frag", "frag", None),
                             ("nv12", "frag", "JF_NV12"), ("ass", "frag", "JF_ASS"),
                             ("bgra", "frag", "JF_BGRA")):
    target = out / f"video.{name}.dksh"
    shader = Path(f"source/shaders/video.{stage}").read_text()
    if define:
        shader = shader.replace("#version 460", f"#version 460\n#define {define} 1", 1)
    input_path = out / f"video.{name}.glsl"
    input_path.write_text(shader)
    subprocess.run(["/opt/devkitpro/tools/bin/uam", "-s", stage, "-o", str(target),
                    str(input_path)], check=True)
    data = target.read_bytes()
    parts.append(f"alignas(4) static const unsigned char video_{name}[] = {{\n")
    for pos in range(0, len(data), 24):
        parts.append(",".join(str(x) for x in data[pos:pos+24]) + ",\n")
    parts.append("};\n")
(out / "video_shaders.h").write_text("".join(parts))
