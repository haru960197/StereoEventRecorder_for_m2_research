#!/bin/bash
set -e
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build . --config Release
