#!/bin/sh
cd "$(dirname "$0")" || exit 1
exec g++ -O2 -std=c++17 -pthread lff.cxx -o lff
