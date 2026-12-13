#!/bin/bash

set -e

__compile_and_install() {
  cmake .. -DCMAKE_INSTALL_PREFIX=/usr
  make -j2
  make install
}

git clone https://github.com/paolostivanin/libbaseencode.git
cd libbaseencode && mkdir build && cd "$_"
  __compile_and_install
cd ../..
git clone https://github.com/paolostivanin/libcotp.git
cd libcotp && mkdir build && cd "$_"
  __compile_and_install
cd ../..

# The upstream release archive includes the Zint writer sources.
if ! pkg-config --atleast-version=3.0.0 zxing || [ ! -f /usr/include/ZXing/ZXingC.h ]; then
  curl -fsSL https://github.com/zxing-cpp/zxing-cpp/releases/download/v3.2.2/zxing-cpp-3.2.2.tar.gz -o zxing.tar.gz
  echo 'b862b3207e482f9259be0f9bde70c009e632969d0caf35807143c80153182dfb  zxing.tar.gz' | sha256sum --check
  cmake -E tar xzf zxing.tar.gz
  cmake -S zxing-cpp-3.2.2 -B zxing-build -DCMAKE_INSTALL_PREFIX=/usr \
    -DCMAKE_BUILD_TYPE=Release -DZXING_C_API=ON -DZXING_EXAMPLES=OFF \
    -DZXING_WRITERS=ON -DZXING_ENABLE_1D=OFF -DZXING_ENABLE_AZTEC=OFF \
    -DZXING_ENABLE_DATAMATRIX=OFF -DZXING_ENABLE_MAXICODE=OFF \
    -DZXING_ENABLE_PDF417=OFF -DZXING_ENABLE_UNICODE=OFF
  cmake --build zxing-build -j2
  cmake --install zxing-build
  ldconfig || true
fi

# zxcvbn-c (password strength). Debian, Ubuntu and Fedora package it and the
# CI jobs install it; Arch only has it in the AUR, so build the pinned tag.
# Its install target builds the library and the dictionary it embeds; the
# dictionary generator is C++, so this needs g++.
if [ ! -f /usr/include/zxcvbn.h ]; then
  git clone --depth 1 --branch v2.6 https://github.com/tsyrogit/zxcvbn-c.git
  cd zxcvbn-c
    make install PREFIX=/usr LIBDIR=/usr/lib
  cd ..
  ldconfig || true
fi
