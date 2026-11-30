#!/usr/bin/env python3

import os
import sys
import logging
import subprocess
import shutil
import multiprocessing

from pathlib import Path

LLVM_ROOT = Path(__file__).parent.resolve()
BUILD_DIR = (LLVM_ROOT / "build").resolve()
PREFIX = Path("/usr/local").resolve()

LOG_FILE = (LLVM_ROOT / "build.llvm.log").resolve()

CC = os.getenv("CC", "clang")
CXX = os.getenv("CXX", "clang++")
LD = os.getenv("LD", "lld")

JOBS = os.getenv("JOBS", str(multiprocessing.cpu_count()))

log = logging.getLogger()
log.setLevel(logging.DEBUG)
log.addHandler(logging.StreamHandler())
log.addHandler(logging.FileHandler(LOG_FILE, mode="w"))


def fail(msg, code=1):
    log.error(msg)
    sys.exit(code)


def run(cmd, what):
    """Run a command, streaming its combined stdout/stderr to the log; exit on failure."""
    # stderr is merged into stdout so a full stderr pipe can't deadlock the reader
    with subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
    ) as proc:
        assert proc.stdout is not None
        for line in proc.stdout:
            log.info(line.rstrip())
    if proc.returncode != 0:
        fail(f"{what} failed with exit code {proc.returncode}", proc.returncode)


def check_env():
    for tool in (CC, CXX, LD, "cmake", "ninja"):
        if not shutil.which(tool):
            fail(f"Tool not found or not executable: {tool}")

    if not (LLVM_ROOT / "llvm" / "CMakeLists.txt").is_file():
        fail(f"{LLVM_ROOT} does not look like an llvm-project checkout (missing llvm/CMakeLists.txt)")


def conf():
    log.info("\n\nConfiguring...")
    run(
        [
            "cmake",
            "-S",
            "llvm",
            "-B",
            BUILD_DIR,
            "-G",
            "Ninja",
            f"-DCMAKE_C_COMPILER={CC}",
            f"-DCMAKE_CXX_COMPILER={CXX}",
            f"-DCMAKE_INSTALL_PREFIX={PREFIX}",
            "-DCMAKE_BUILD_TYPE=RelWithDebInfo",
            "-DLLVM_BUILD_INSTRUMENTED_COVERAGE=OFF",
            "-DLLVM_BUILD_LLVM_DYLIB=ON",
            "-DLLVM_ENABLE_BINDINGS=ON",
            "-DLLVM_ENABLE_IDE=OFF",
            "-DLLVM_ENABLE_LTO=OFF",
            "-DLLVM_ENABLE_ZLIB=ON",
            "-DLLVM_ENABLE_PROJECTS=clang;lld",
            "-DLLVM_ENABLE_RUNTIMES=compiler-rt",
            "-DLLVM_ENABLE_RTTI=ON",
            "-DLLVM_INSTALL_UTILS=ON",
            "-DLLVM_LINK_LLVM_DYLIB=ON",
            "-DLLVM_OPTIMIZED_TABLEGEN=ON",
            "-DLLVM_STATIC_LINK_CXX_STDLIB=OFF",
            f"-DLLVM_USE_LINKER={LD}",
            "-DLLVM_TARGETS_TO_BUILD=X86",
            "-DLLVM_PARALLEL_LINK_JOBS=3",
        ],
        "Configuration",
    )
    log.info("Configuration completed\n\n")


def build():
    log.info("\n\nBuilding...")
    run(["cmake", "--build", BUILD_DIR, "--parallel", JOBS, "--verbose"], "Build")
    log.info("Build completed\n\n")


def main():
    log.info(f"LLVM root directory:    {LLVM_ROOT}")
    log.info(f"LLVM build directory:   {BUILD_DIR}")
    os.chdir(LLVM_ROOT)

    check_env()
    conf()
    build()


if __name__ == "__main__":
    main()
