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

# zxcvbn-c (password strength). Debian, Ubuntu and Fedora package it and the
# CI jobs install it; Arch only has it in the AUR, so build the pinned tag.
# Its install target builds the library and the dictionary it embeds; the
# dictionary generator is C++, so this needs g++. Fedora's package puts the
# header in /usr/include/zxcvbn.
if [ ! -f /usr/include/zxcvbn.h ] && [ ! -f /usr/include/zxcvbn/zxcvbn.h ]; then
  git clone --depth 1 --branch v2.6 https://github.com/tsyrogit/zxcvbn-c.git
  cd zxcvbn-c
    make install PREFIX=/usr LIBDIR=/usr/lib
  cd ..
  ldconfig || true
fi
