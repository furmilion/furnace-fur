#!/bin/bash
# build probe_cutoffres against the extracted SVF block of the shipped chip
cd "$(dirname "$0")"
python3 extract_svf.py >/dev/null 2>&1
g++ -O2 -std=c++14 -I. -o probe_cutoffres probe_cutoffres.cpp
