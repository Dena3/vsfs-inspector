#!/bin/sh
# Build the extra edge-case images, then run statimg on each one,
# plus a truncated image and the wrong-argument-count case.
set -u
cd "$(dirname "$0")/.."
make -s
python3 tests/make_edge_images.py tests/edge_imgs
head -c 1000 test_imgs/clean.img > tests/edge_imgs/truncated.img
for img in tests/edge_imgs/*.img; do
    echo "--- $img"
    ./statimg "$img"
    echo "exit=$?"
done
echo "--- no arguments"
./statimg
echo "exit=$?"
