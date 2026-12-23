#!/usr/bin/env python3
"""Check that key numbers repeated across documentation stay in sync.

The repository quotes a few values in more than one place: the project version
(CMake, header macros, README FetchContent tags and version rows), the default
slot-table size, the documented test count, and the S7 benchmark ratios. This
script recomputes each from its source and reports any documentation value that
disagrees. It is intentionally small and dependency-free; run it from anywhere,
paths are resolved from the repository root.
"""

import re
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
README_VARIANTS = ["README.md", "README.zh-CN.md", "README.ja.md", "README.ko.md"]
ERRORS = []
CHECKED = []


def fail(message):
    ERRORS.append(message)


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8-sig")


def check_version():
    cmake = read("CMakeLists.txt")
    m = re.search(r"project\s*\([^)]*?VERSION\s+(\d+)\.(\d+)\.(\d+)", cmake)
    if not m:
        fail("CMakeLists.txt: no project(VERSION x.y.z) found")
        return None
    version = tuple(int(part) for part in m.groups())

    header = read("include/recursive_shared_mutex/recursive_shared_mutex.hpp")
    header_parts = []
    for name in ("MAJOR", "MINOR", "PATCH"):
        hm = re.search(r"#define\s+RSM_VERSION_%s\s+(\d+)" % name, header)
        if not hm:
            fail("recursive_shared_mutex.hpp: no RSM_VERSION_%s define" % name)
            return None
        header_parts.append(int(hm.group(1)))
    if tuple(header_parts) != version:
        fail("version mismatch: CMakeLists.txt %s vs header %s" % (fmt(version), fmt(tuple(header_parts))))

    joined = "/".join(str(part) for part in version)
    for name in README_VARIANTS:
        text = read(name)
        tags = re.findall(r"GIT_TAG\s+v(\d+\.\d+\.\d+)", text)
        if not tags:
            fail("%s: no FetchContent GIT_TAG vX.Y.Z found" % name)
        for tag in tags:
            if tuple(int(part) for part in tag.split(".")) != version:
                fail("%s: GIT_TAG v%s does not match version %s" % (name, tag, fmt(version)))
        row = next((line for line in text.splitlines() if "RSM_VERSION_MAJOR/MINOR/PATCH" in line), None)
        if row is None:
            fail("%s: no RSM_VERSION_MAJOR/MINOR/PATCH row found" % name)
        elif "`%s`" % joined not in row:
            fail("%s: RSM_VERSION row does not say `%s`" % (name, joined))

    CHECKED.append("version %s" % fmt(version))
    return version, header


def fmt(version):
    return ".".join(str(part) for part in version)


def check_slot_count(header):
    m = re.search(r"#define\s+RSM_SHARED_SLOT_COUNT\s+(\d+)", header)
    if not m:
        fail("recursive_shared_mutex.hpp: no default RSM_SHARED_SLOT_COUNT found")
        return
    default = m.group(1)
    for name in README_VARIANTS:
        text = read(name)
        row = next((line for line in text.splitlines() if line.startswith("| `RSM_SHARED_SLOT_COUNT`")), None)
        if row is None:
            fail("%s: no RSM_SHARED_SLOT_COUNT table row found" % name)
        elif "`%s`" % default not in row:
            fail("%s: RSM_SHARED_SLOT_COUNT default does not match header (%s)" % (name, default))
    CHECKED.append("slot default %s" % default)


def count_tests():
    catch2 = 0
    for path in sorted((ROOT / "tests").glob("test_*.cpp")):
        catch2 += len(re.findall(r"(?m)^\s*TEST_CASE\s*\(", path.read_text(encoding="utf-8-sig")))
    cmake = read("tests/CMakeLists.txt")
    all_tests = re.findall(r"add_test\s*\(\s*NAME\s+(\w+)", cmake)
    stress_block = re.search(r"if\s*\(\s*RSM_BUILD_STRESS\s*\)(.*?)endif\s*\(", cmake, re.S)
    optional = re.findall(r"add_test\s*\(\s*NAME\s+(\w+)", stress_block.group(1)) if stress_block else []
    base = catch2 + len(all_tests) - len(optional)
    total = base + len(optional)
    return base, total


def check_test_count(version):
    base, total = count_tests()
    version_text = fmt(version)

    english = read("docs/validation.md")
    m = re.search(
        r"\((\d+) tests at v(\d+\.\d+\.\d+)(?:, (\d+) with `RSM_BUILD_STRESS=ON`)?\)",
        english,
    )
    if not m:
        fail("docs/validation.md: no '(N tests at vX.Y.Z...)' claim found")
    else:
        claimed_base, claimed_version, claimed_total = int(m.group(1)), m.group(2), m.group(3)
        if claimed_version == version_text:
            if claimed_base != base:
                fail("docs/validation.md: claims %d tests, tree has %d" % (claimed_base, base))
            if claimed_total is not None and int(claimed_total) != total:
                fail("docs/validation.md: claims %s tests with RSM_BUILD_STRESS, tree has %d" % (claimed_total, total))

    chinese = read("docs/validation.zh-CN.md")
    mc = re.search(
        r"（v(\d+\.\d+\.\d+) 为 (\d+) 个测试(?:，启用 `RSM_BUILD_STRESS=ON` 时为 (\d+) 个)?）",
        chinese,
    )
    if not mc:
        fail("docs/validation.zh-CN.md: no '(vX.Y.Z 为 N 个测试...)' claim found")
    else:
        c_version, c_base, c_total = mc.group(1), int(mc.group(2)), mc.group(3)
        if c_version == version_text:
            if c_base != base:
                fail("docs/validation.zh-CN.md: claims %d tests, tree has %d" % (c_base, base))
            if c_total is not None and int(c_total) != total:
                fail("docs/validation.zh-CN.md: claims %s tests with RSM_BUILD_STRESS, tree has %d" % (c_total, total))

    CHECKED.append("%d tests (%d with RSM_BUILD_STRESS)" % (base, total))


def tolerance(stated):
    decimals = len(stated.split(".")[1]) if "." in stated else 0
    return 0.5 * (10 ** -decimals) + 1e-9


def check_benchmark_ratios():
    notes = read("docs/platform-notes.md")
    rows = re.findall(
        r"(?m)^\|\s*([^|]+?)\s*\|\s*([\d,]+) ops/s\s*\|\s*([\d,]+) ops/s\s*\|\s*\*\*([\d.]+)×\*\*\s*\|$",
        notes,
    )
    if len(rows) < 3:
        fail("docs/platform-notes.md §2: expected 3 S7 rows with ops/s, found %d" % len(rows))
        return
    expected = []
    for _name, base_text, lib_text, stated in rows[:3]:
        base = int(base_text.replace(",", ""))
        lib = int(lib_text.replace(",", ""))
        actual = lib / base
        if abs(actual - float(stated)) > tolerance(stated):
            fail("docs/platform-notes.md §2: ratio %s× does not match %d / %d = %.4f" % (stated, lib, base, actual))
        expected.append(actual)

    native = re.search(r"S7 shape vs[^|]*\|\s*[\d.]+×\s*\|\s*\*\*([\d.]+)×\*\*", notes)
    if not native:
        fail("docs/platform-notes.md §6: no 'S7 shape vs std::recursive_mutex' row found")
        return
    expected.append(float(native.group(1)))

    for name in README_VARIANTS:
        text = read(name)
        ratios = re.findall(r"(?m)^\|[^\n]*ops/s[^\n]*\*\*([\d.]+)×\*\*\s*\|\s*$", text)
        if len(ratios) != len(expected):
            fail("%s: expected %d S7 benchmark rows, found %d" % (name, len(expected), len(ratios)))
            continue
        for index, (stated, actual) in enumerate(zip(ratios, expected), start=1):
            if abs(actual - float(stated)) > tolerance(stated):
                fail("%s: S7 row %d says %s×, platform-notes says %.4f×" % (name, index, stated, actual))

    CHECKED.append("%d S7 ratios" % len(expected))


def main():
    version_and_header = check_version()
    if version_and_header is not None:
        version, header = version_and_header
        check_slot_count(header)
        check_test_count(version)
    check_benchmark_ratios()

    if ERRORS:
        for message in ERRORS:
            print("check_doc_numbers: %s" % message, file=sys.stderr)
        print("check_doc_numbers: %d mismatch(es)" % len(ERRORS), file=sys.stderr)
        return 1
    print("check_doc_numbers: clean (%s)" % ", ".join(CHECKED))
    return 0


if __name__ == "__main__":
    sys.exit(main())
