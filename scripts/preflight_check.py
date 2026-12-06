#!/usr/bin/env python3
"""推送前静态预检：拦截无需 Windows 编译器就能发现的 CI 失败。

覆盖：
  A. workflow 里 pwsh 多行命令的续行符（漏反引号 -> "-Dxxx 不是 cmdlet"）
  B. 条件编译宏覆盖（symbol 用到了，但所在分支没排除 SNOW_DIAGNOSTICS_NO_CRASHPAD 之类）
  C. static_assert(std::size(表) == N) 的 N 与实际条目数是否一致（C2607）
  D. CI 传的 -D 开关是否在 CMake 里真的声明过（拼错/漏声明）
  E. 版本号是否满足 CMakeLists 的三段式正则

用法： python3 preflight_check.py <repo根目录>
退出码 1 = 有阻断问题。
"""
import os
import re
import sys

FAIL = []
WARN = []

# Windows 控制台默认 cp1252，中文输出会 UnicodeEncodeError
try:
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
except Exception:
    pass


def add(msg):
    FAIL.append(msg)


def strip_comments(text):
    """去掉 /* */ 与 // 注释，保留字符串字面量内容用于行号对齐（用空行占位）。"""
    out = []
    i, n = 0, len(text)
    in_block = False
    while i < n:
        if in_block:
            if text.startswith("*/", i):
                in_block = False
                i += 2
                continue
            out.append("\n" if text[i] == "\n" else " ")
            i += 1
            continue
        if text.startswith("/*", i):
            in_block = True
            i += 2
            continue
        if text.startswith("//", i):
            j = text.find("\n", i)
            if j < -0:
                pass
            if j == -1:
                out.append(" " * (n - i))
                i = n
            else:
                out.append(" " * (j - i))
                i = j
            continue
        if text[i] in "\"'":
            q = text[i]
            out.append(q)
            i += 1
            while i < n:
                if text[i] == "\\" and i + 1 < n:
                    out.append(text[i])
                    out.append(text[i + 1])
                    i += 2
                    continue
                out.append(text[i])
                if text[i] == q:
                    i += 1
                    break
                i += 1
            continue
        out.append(text[i])
        i += 1
    return "".join(out)


# ---------- A. pwsh 续行符 ----------
def check_workflow_continuations(root):
    wf_dir = os.path.join(root, ".github", "workflows")
    if not os.path.isdir(wf_dir):
        return
    for fn in sorted(os.listdir(wf_dir)):
        if not fn.endswith((".yml", ".yaml")):
            continue
        path = os.path.join(wf_dir, fn)
        lines = open(path, encoding="utf-8").read().splitlines()
        in_run = False
        run_indent = 0
        prev_cmd = None
        for idx, raw in enumerate(lines, 1):
            if not raw.strip():
                continue
            indent = len(raw) - len(raw.lstrip())
            s = raw.strip()
            if re.match(r"^(-\s+)?run:\s*[|>]-?\s*$", s):
                # 只在 pwsh/powershell 的 run 块里查反引号续行
                shell = ""
                for back in range(idx - 2, max(idx - 8, -1), -1):
                    m2 = re.search(r"shell:\s*(\S+)", lines[back])
                    if m2:
                        shell = m2.group(1).lower()
                        break
                in_run = ("pwsh" in shell) or ("powershell" in shell)
                run_indent = indent
                prev_cmd = None
                continue
            if in_run:
                if indent <= run_indent and not s.startswith("#"):
                    in_run = False
                    prev_cmd = None
                    continue
                if s.startswith("#"):
                    continue
                if prev_cmd and s.startswith("-"):
                    if not (prev_cmd.endswith("`") or prev_cmd.endswith("\\")):
                        add(f"{fn}:{idx}: 上一行缺少 PowerShell 续行反引号，"
                            f"以 '-' 开头的参数会被当成独立命令： {s}")
                prev_cmd = s


# ---------- B. 条件编译宏覆盖 ----------
GUARD_PAIRS = [
    # symbol 前缀, 允许"使用该 symbol"的必需条件（满足其一即可）
    (r"\bbase::", "SNOW_DIAGNOSTICS_NO_CRASHPAD"),
    (r"\bcrashpad::", "SNOW_DIAGNOSTICS_NO_CRASHPAD"),
]


def parse_directive(s):
    m = re.match(r"#\s*(ifdef|ifndef|if|elif|else|endif)\b(.*)$", s)
    return (m.group(1), m.group(2).strip()) if m else (None, None)


def guard_allows(active, macro):
    """active 是 [(排除该宏的条件表达式, 是否该宏的 else 分支)]"""
    for expr, is_else in active:
        if is_else and macro in expr:
            return True
        if f"!defined({macro})" in expr or f"!{macro}" in expr:
            return True
    return False


def block_has_macro_guard(stack, macro):
    """返回 True 表示当前分支已排除该宏（即 crashpad 被关闭）"""
    active = []
    for cond, is_else in stack:
        active.append((cond or "", is_else))
    return guard_allows(active, macro)


def check_guard_coverage(root, macro="SNOW_DIAGNOSTICS_NO_CRASHPAD"):
    for dirpath, _, files in os.walk(root):
        if any(p in dirpath for p in (".git", "build", ".tools", "third_party")):
            continue
        for fn in files:
            if not fn.endswith((".cpp", ".cc", ".h", ".hpp", ".c")):
                continue
            path = os.path.join(dirpath, fn)
            try:
                raw = open(path, encoding="utf-8", errors="ignore").read()
            except OSError:
                continue
            code = strip_comments(raw)
            if macro not in code:
                continue
            lines = code.splitlines()
            stack = []  # [(cond_expr, is_else)]
            for idx, line in enumerate(lines, 1):
                s = line.strip()
                kind, expr = parse_directive(s)
                if kind in ("if", "ifdef", "ifndef"):
                    cond = expr if kind == "if" else (
                        f"defined({expr})" if kind == "ifdef" else f"!defined({expr})")
                    stack.append((cond, False))
                    continue
                if kind == "else":
                    if stack:
                        cond, _ = stack.pop()
                        stack.append((cond, True))
                    continue
                if kind == "elif":
                    if stack:
                        cond, _ = stack.pop()
                        stack.append((expr or cond, False))
                    continue
                if kind == "endif":
                    if stack:
                        stack.pop()
                    continue
                for pattern, need in GUARD_PAIRS:
                    if not re.search(pattern, line):
                        continue
                    if not block_has_macro_guard(stack, need):
                        rel = os.path.relpath(path, root)
                        add(f"{rel}:{idx}: 用到 crashpad 类型但没有排除 {need}： {s[:120]}")
                    break


# ---------- C. 计数断言 ----------
C_KEY_ASSERT = re.compile(r"static_assert\s*\(\s*std::size\(\s*(?:detail::)?(\w+)\s*\)\s*==\s*(\d+)")


def check_key_count_asserts(root, key="kCloudSettingKeys"):
    header = None
    for dirpath, _, files in os.walk(root):
        if any(p in dirpath for p in (".git", "build", ".tools")):
            continue
        if "cloudsyncconfigurationkeys_p.h" in files:
            header = os.path.join(dirpath, "cloudsyncconfigurationkeys_p.h")
            break
    if not header:
        return
    htext = strip_comments(open(header, encoding="utf-8", errors="ignore").read())
    m = re.search(re.escape(key) + r"\s*\[\s*\]\s*=\s*\{", htext)
    if not m:
        return
    depth, i, n = 0, m.end() - 1, len(htext)
    count, top_level_items = 0, False
    while i < n:
        c = htext[i]
        if c in "{([":
            depth += 1
            if depth == 1:
                i += 1
                continue
        elif c in "})]":
            depth -= 1
            if depth == 0:
                break
        elif depth == 1:
            if c == ",":
                if top_level_items:
                    count += 1
                    top_level_items = False
            elif not c.isspace():
                top_level_items = True
        i += 1
    if top_level_items:
        count += 1
    for dirpath, _, files in os.walk(root):
        if any(p in dirpath for p in (".git", "build", ".tools")):
            continue
        for fn in files:
            if not fn.endswith((".cpp", ".cc", ".h", ".hpp")):
                continue
            path = os.path.join(dirpath, fn)
            text = strip_comments(open(path, encoding="utf-8", errors="ignore").read())
            for mm in C_KEY_ASSERT.finditer(text):
                name, declared = mm.group(1), int(mm.group(2))
                if name != key:
                    continue
                if declared != count:
                    line = text[:mm.start()].count("\n") + 1
                    add(f"{os.path.relpath(path, root)}:{line}: 断言 {key} 有 {declared} 项，"
                        f"实际 {count} 项 —— 必报 C2607")


# ---------- D. CI 的 -D 开关是否声明 ----------
DECL = re.compile(r"(?:option|set|cmake_dependent_option)\s*\(\s*([A-Za-z_][A-Za-z0-9_]*)")


def declared_options(root):
    names = set()
    for fn in ("CMakeLists.txt",):
        p = os.path.join(root, fn)
        if os.path.exists(p):
            for m in DECL.finditer(strip_comments(open(p, encoding="utf-8", errors="ignore").read())):
                names.add(m.group(1))
    cmake_dir = os.path.join(root, "cmake")
    if os.path.isdir(cmake_dir):
        for fn in os.listdir(cmake_dir):
            if fn.endswith(".cmake"):
                p = os.path.join(cmake_dir, fn)
                for m in DECL.finditer(strip_comments(open(p, encoding="utf-8", errors="ignore").read())):
                    names.add(m.group(1))
    return names


def check_ci_flags(root):
    names = declared_options(root)
    wf_dir = os.path.join(root, ".github", "workflows")
    if not os.path.isdir(wf_dir) or not names:
        return
    for fn in sorted(os.listdir(wf_dir)):
        if not fn.endswith((".yml", ".yaml")):
            continue
        text = open(os.path.join(wf_dir, fn), encoding="utf-8").read()
        for idx, line in enumerate(text.splitlines(), 1):
            for m in re.finditer(r"-D([A-Za-z_][A-Za-z0-9_]*)(?==|\"|:|=)", line):
                opt = m.group(1)
                if opt.startswith(("CMAKE_", "VCPKG_")):
                    continue
                if opt not in names:
                    add(f"{fn}:{idx}: CI 传了 -D{opt}，但 CMake 里查不到 option()/set() 声明")



# ---------- F. 头文件声明的函数被定义进匿名命名空间（内部链接 -> LNK2001） ----------
DEF_RE = re.compile(r"^([A-Za-z_][\w:<>,\*&\s]*?)\s+([A-Za-z_]\w*)\s*\(")
ANON_OPEN = re.compile(r"^namespace\s*\{")


def check_anonymous_namespace_definitions(root):
    header_names = set()
    for dirpath, _, files in os.walk(root):
        if any(p in dirpath for p in (".git", "build", ".tools", "third_party")):
            continue
        for fn in files:
            if not fn.endswith((".h", ".hpp")):
                continue
            text = open(os.path.join(dirpath, fn), encoding="utf-8", errors="ignore").read()
            for m in re.finditer(r"\b([A-Za-z_]\w*)\s*\(", text):
                header_names.add(m.group(1))
    if not header_names:
        return
    for dirpath, _, files in os.walk(root):
        if any(p in dirpath for p in (".git", "build", ".tools", "third_party")):
            continue
        for fn in files:
            if not fn.endswith((".cpp", ".cc", ".c")):
                continue
            path = os.path.join(dirpath, fn)
            code = strip_comments(open(path, encoding="utf-8", errors="ignore").read())
            depth = 0
            anon_depth = 0
            for idx, line in enumerate(code.splitlines(), 1):
                if line.startswith("namespace") and ANON_OPEN.match(line.strip()):
                    if depth >= anon_depth:
                        anon_depth = depth + 1
                m = DEF_RE.match(line)
                if m and anon_depth > 0 and depth + 1 >= anon_depth:
                    ret = m.group(1)
                    if ("shared_ptr" in ret or "unique_ptr" in ret):
                        name = m.group(2)
                        if name in header_names and name not in ("if", "for", "while", "switch", "return"):
                            rel = os.path.relpath(path, root)
                            WARN.append(f"{rel}:{idx}: 函数 {name}() 在匿名命名空间内定义，"
                                        f"但头文件里声明过 —— 检查是否漏了外部链接")
                depth += line.count("{") - line.count("}")
                if depth < anon_depth:
                    anon_depth = 0
                if depth < 0:
                    depth = 0



# ---------- G. 命名空间闭合注释与开启次数是否匹配（多一个 } 就是 C2059） ----------
NS_OPEN = re.compile(r"namespace\s+([A-Za-z_][\w:]*)\s*{")
NS_CLOSE_LINE = re.compile(r"}\s*//\s*namespace(?:\s+([A-Za-z_][\w:]*))?")


def check_namespace_balance(root):
    for dirpath, _, files in os.walk(root):
        if any(p in dirpath for p in (".git", "build", ".tools", "third_party")):
            continue
        for fn in files:
            if not fn.endswith((".cpp", ".cc", ".c", ".h", ".hpp")):
                continue
            path = os.path.join(dirpath, fn)
            # 这里必须用原文：闭合注释本身就在 // 后面，去注释后信息会丢失
            code = open(path, encoding="utf-8", errors="ignore").read()
            opens, closes, first_line = {}, {}, {}
            for idx, line in enumerate(code.splitlines(), 1):
                for m in NS_OPEN.finditer(line):
                    opens[m.group(1)] = opens.get(m.group(1), 0) + 1
                for m in NS_CLOSE_LINE.finditer(line):
                    name = m.group(1) or "<anonymous>"
                    closes[name] = closes.get(name, 0) + 1
                    first_line.setdefault(name, idx)
            for name, cnt in closes.items():
                if name == "<anonymous>":
                    continue
                if cnt > opens.get(name, 0):
                    rel = os.path.relpath(path, root)
                    add(f"{rel}:{first_line[name]}: `}} // namespace {name}` 出现 {cnt} 次，"
                        f"但 `namespace {name} {{` 只开了 {opens.get(name,0)} 次 —— 多半多了一个右括号")


# ---------- H. vcpkg overlay 端口的 CRT 联动 ----------
def check_overlay_crt(root):
    """动态 triplet 构建时，端口里硬编码 VCPKG_CRT_LINKAGE static 会让 .lib 变 /MT，
    与 /MD 主程序在链接期撞 LNK2038。要求必须用 SNOW_VCPKG_DYNAMIC_CRT 守卫。"""
    ports_dir = os.path.join(root, "cmake", "vcpkg-overlay-ports")
    if not os.path.isdir(ports_dir):
        return
    for name in sorted(os.listdir(ports_dir)):
        pf = os.path.join(ports_dir, name, "portfile.cmake")
        if not os.path.exists(pf):
            continue
        text = open(pf, encoding="utf-8", errors="ignore").read()
        if "set(VCPKG_CRT_LINKAGE static)" not in text:
            continue
        if "SNOW_VCPKG_DYNAMIC_CRT" not in text:
            if name == "crashpad":
                # crashpad 只喂给静态 CRT 的 snow_ocr_process，且便携构建已关闭崩溃上报
                WARN.append(f"cmake/vcpkg-overlay-ports/{name}/portfile.cmake: 固定 /MT（已知，不参与主程序链接）")
            else:
                add(f"cmake/vcpkg-overlay-ports/{name}/portfile.cmake: 无条件把 VCPKG_CRT_LINKAGE 设为 static，"
                    f"动态 triplet 下会产出 /MT 库并触发 LNK2038；请用 if(NOT SNOW_VCPKG_DYNAMIC_CRT) 守卫")
    for t in ("x64-windows.cmake", "arm64-windows.cmake"):
        tf = os.path.join(root, "cmake", "vcpkg-overlay-triplets", t)
        if not os.path.exists(tf):
            continue
        text = open(tf, encoding="utf-8", errors="ignore").read()
        if "VCPKG_CRT_LINKAGE dynamic" in text and "SNOW_VCPKG_DYNAMIC_CRT" not in text:
            add(f"cmake/vcpkg-overlay-triplets/{t}: 动态 triplet 未定义 SNOW_VCPKG_DYNAMIC_CRT，"
                f"端口无法感知动态 CRT")


# ---------- E. 版本号 ----------
def check_version(root):
    p = os.path.join(root, "CMakeLists.txt")
    if not os.path.exists(p):
        return
    text = open(p, encoding="utf-8", errors="ignore").read()
    m = re.search(r'set\(\s*SNOW_SHOT_VERSION\s+"([^"]*)"', text)
    if not m:
        add("CMakeLists.txt: 找不到 SNOW_SHOT_VERSION")
        return
    v = m.group(1)
    if not re.match(r"^\d+\.\d+\.\d+$", v):
        add(f"CMakeLists.txt: SNOW_SHOT_VERSION=\"{v}\" 不满足 ^\\d+\\.\\d+\\.\\d+$，"
            f"project() 会 FATAL_ERROR")


def main():
    root = sys.argv[1] if len(sys.argv) > 1 else "."
    if not os.path.isdir(root):
        print(f"目录不存在：{root}")
        return 2
    check_workflow_continuations(root)
    check_guard_coverage(root)
    check_key_count_asserts(root)
    check_ci_flags(root)
    check_version(root)
    check_anonymous_namespace_definitions(root)
    check_namespace_balance(root)
    check_overlay_crt(root)

    print(f"预检目录：{root}")
    if WARN:
        print(f"\n提示 {len(WARN)} 条（不阻断）：")
        for msg in WARN:
            print(f"  - {msg}")
    if FAIL:
        print(f"\n阻断项 {len(FAIL)} 条：")
        for i, msg in enumerate(FAIL, 1):
            print(f"  {i}. {msg}")
        return 1
    print("\n通过：续行符 / 条件编译 / 计数断言 / CI 开关 / 版本号 / 端口 CRT 联动 均未发现问题")
    return 0


if __name__ == "__main__":
    sys.exit(main())
