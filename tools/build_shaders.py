# Compila los shaders HLSL a bytecode con fxc (Windows SDK) y genera build/shaders_gen.h
# Uso: python tools/build_shaders.py [--stub]
import glob, os, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "build", "shaders_gen.h")
SH = os.path.join(ROOT, "src", "shaders")
FFX = os.path.join(ROOT, "third_party", "ffx")

ENTRIES = [
    ("fg.hlsl", "CSLuma", "cs_5_0", []),
    ("fg.hlsl", "CSDown", "cs_5_0", []),
    ("fg.hlsl", "CSDiff", "cs_5_0", []),
    ("fg.hlsl", "CSMotionCoarse", "cs_5_0", []),
    ("fg.hlsl", "CSMotionRefine", "cs_5_0", []),
    ("fg.hlsl", "CSMotionLK", "cs_5_0", []),
    ("fg.hlsl", "CSWarp", "cs_5_0", []),
    ("fg.hlsl", "VSFull", "vs_5_0", []),
    ("fg.hlsl", "PSCopy", "ps_5_0", []),
    ("fsr.hlsl", "CSEasu", "cs_5_0", ["EASU"]),
    ("fsr.hlsl", "PSRcas", "ps_5_0", ["RCAS"]),
]


def find_fxc():
    cands = glob.glob(r"C:\Program Files (x86)\Windows Kits\10\bin\10.*\x64\fxc.exe")
    cands.sort()
    return cands[-1] if cands else None


def main():
    os.makedirs(os.path.dirname(OUT), exist_ok=True)
    stub = "--stub" in sys.argv
    parts = ["// Generado automaticamente por tools/build_shaders.py\n#pragma once\n"]
    if stub:
        for _, e, _, _ in ENTRIES:
            parts.append("static const unsigned char g_%s[] = { 0 };\n" % e)
    else:
        fxc = find_fxc()
        if not fxc:
            print("ERROR: no se encontro fxc.exe")
            sys.exit(1)
        print("fxc:", fxc)
        tmpdir = os.path.join(ROOT, "build", "sh")
        os.makedirs(tmpdir, exist_ok=True)
        for f, e, prof, defs in ENTRIES:
            hdr = os.path.join(tmpdir, e + ".h")
            cmd = [fxc, "/nologo", "/O3", "/T", prof, "/E", e, "/Vn", "g_" + e, "/Fh", hdr, "/I", FFX]
            for d in defs:
                cmd += ["/D", d + "=1"]
            cmd.append(os.path.join(SH, f))
            print(" ".join(cmd))
            r = subprocess.run(cmd, capture_output=True, text=True)
            print(r.stdout)
            print(r.stderr)
            if r.returncode != 0:
                print("ERROR compilando", e)
                sys.exit(1)
            with open(hdr, encoding="latin-1") as fh:
                txt = fh.read().replace("const BYTE", "static const unsigned char")
            parts.append(txt + "\n")
    with open(OUT, "w") as fh:
        fh.write("".join(parts))
    print("OK", OUT)


if __name__ == "__main__":
    main()
