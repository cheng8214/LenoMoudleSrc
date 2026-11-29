# embed_sys.py -- 把两个签名驱动内嵌成 C 数组，让 hwcore.dll 单文件就能装驱动
import os

OUT = r"D:\HwCore\src\hw_embed_drv.c"
DRVS = [
    ("g_drv_winring0", r"D:\HwCore\bin\drv\WinRing0x64.sys"),
    ("g_drv_rwdrv", r"D:\HwCore\bin\drv\RwDrv.sys"),
]

lines = [
    "/*",
    " * hw_embed_drv.c -- 由 tools/embed_sys.py 自动生成，勿手改",
    " *",
    " * 目的：图吧工具的驱动是内嵌在 exe 里的（反汇编确认 107 个 PE 带内嵌 .sys），",
    " * 所以拷一个 exe 到新机器就能直接用。这里做同样的事：把签名驱动嵌进 DLL，",
    " * 运行时释放到 %TEMP%\\hwcore_drv\\ 再 CreateService，做到「只拷 hwcore.dll」即可。",
    " */",
    "",
]

total = 0
for name, path in DRVS:
    with open(path, "rb") as f:
        data = f.read()
    total += len(data)
    lines.append("/* %s -- %d bytes (%s) */" % (os.path.basename(path), len(data), name))
    lines.append("const unsigned char %s[] = {" % name)
    for i in range(0, len(data), 16):
        chunk = data[i:i + 16]
        lines.append("    " + ",".join("0x%02X" % b for b in chunk) + ",")
    lines.append("};")
    lines.append("const unsigned int %s_len = %d;" % (name, len(data)))
    lines.append("")

with open(OUT, "w", encoding="utf-8", newline="\n") as f:
    f.write("\n".join(lines))

print("wrote %s (%d bytes of driver data)" % (OUT, total))