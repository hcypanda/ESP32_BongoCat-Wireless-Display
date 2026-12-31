# PyInstaller 运行时钩子：在 DeskPet-Cast-Tool.py 执行之前运行。
# 目的：Windows 控制台/重定向管道默认是 GBK 编码，而 DeskPet-Cast-Tool.py 里含有 emoji
# （如 "⚠️"），print 时会抛 UnicodeEncodeError 导致程序直接崩掉。
# 这里把标准流设成“遇到无法编码的字符就替换成 ?”，中文仍按控制台编码正常输出，
# 只是 emoji 变成 ?，不影响任何功能。
import sys

for _stream in (sys.stdout, sys.stderr):
    try:
        if _stream is not None and hasattr(_stream, "reconfigure"):
            _stream.reconfigure(errors="replace")
    except Exception:
        pass
