#!/bin/bash

set -e

# Check arguments
COMPILE=true
MAGIC=0x50505050
echo "[~] Usage: $0 [-m/--magic magic_value] [-n/--nocompile-llvm]"

while [[ $# -gt 0 ]]; do
  case $1 in
    -m|--magic)
      MAGIC="$2"
      shift
      shift
      ;;
    -n|--nocompile-llvm)
      COMPILE=false
      shift
      ;;
    -*|--*)
      echo "Unknown option $1"
      exit 1
      ;;
    *)
      POSITIONAL_ARGS+=("$1")
      shift
      ;;
  esac
done

echo "[~] Using $MAGIC as magic value"

# Compile llvm
if [[ "$COMPILE" = true ]] ; then
  echo "[~] Building LLVM..."
  ./build_llvm.py > log_llvm.txt 2>&1

  if grep -q "error:" log_llvm.txt; then
    cat log_llvm.txt
    exit 1
  fi
fi

# Compile & prepare teasan utilities
echo "[~] Building teasan utilities"
cd teasan_utils
(
  make clean
  make "CFLAGS=-DTEASAN_MAGIC=$MAGIC"
) > ../log_utils.txt 2>&1

cd ..

# Copy utilities to /tmp/
echo "[~] Copying teasan utilities to /tmp/"
cp teasan_utils/teasan_handler.bc /tmp/
cp teasan_utils/libteasan.a /tmp/

# Compile test program
echo "[~] Compiling test program"

# Construct Teasan options
TEASAN_OPTS=""
TEASAN_OPTS="$TEASAN_OPTS -L/tmp/ -lteasan -Wl,--section-start=.teasan_signal_section=$MAGIC"
TEASAN_OPTS="$TEASAN_OPTS -mllvm -teasan -mllvm -teasan-magic=$MAGIC"
TEASAN_OPTS="$TEASAN_OPTS -mllvm -teasan-handler=teasan_handler_divert_smc"

#TEASAN_OPTS="$TEASAN_OPTS -mllvm -teasan-no-loads"
#TEASAN_OPTS="$TEASAN_OPTS -mllvm -teasan-no-branches"
#TEASAN_OPTS="$TEASAN_OPTS -mllvm -teasan-no-calls"

BASIC_OPTS="-no-pie -g -O2"

TEASAN_MODE=verbose ./build/bin/clang $TEASAN_OPTS $BASIC_OPTS test_spectre_v1.c -o spectre1
