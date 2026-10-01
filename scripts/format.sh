#!/bin/bash

find . -type f \( -name "*.cpp" -o -name "*.hpp" \) \
  ! -path "./build*/*" \
  ! -path "./.git/*" \
  ! -path "*/doctest.h" \
  -exec clang-format -i -style=file {} +