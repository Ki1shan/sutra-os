#!/bin/bash
set -e
export PREFIX="/opt/cross"
export TARGET=x86_64-elf
export PATH="$PREFIX/bin:$PATH"

mkdir -p /tmp/sutra-build
cd /tmp/sutra-build

echo "Building x86_64-elf cross toolchain in /tmp/sutra-build, installing to $PREFIX"
sudo mkdir -p "$PREFIX"
sudo chown $USER:$USER "$PREFIX"
mkdir -p src build-binutils build-gcc

cd src
if [ ! -f binutils-2.43.1.tar.gz ]; then
    wget https://ftp.gnu.org/gnu/binutils/binutils-2.43.1.tar.gz
fi
if [ ! -f gcc-14.2.0.tar.gz ]; then
    wget https://ftp.gnu.org/gnu/gcc/gcc-14.2.0/gcc-14.2.0.tar.gz
fi

rm -rf binutils-2.43.1 gcc-14.2.0
tar -xf binutils-2.43.1.tar.gz
tar -xf gcc-14.2.0.tar.gz

cd ../build-binutils
../src/binutils-2.43.1/configure --target=$TARGET --prefix="$PREFIX" --with-sysroot --disable-nls --disable-werror
make -j$(nproc)
make install

cd ../build-gcc
cd ../src/gcc-14.2.0
./contrib/download_prerequisites
cd ../../build-gcc

../src/gcc-14.2.0/configure --target=$TARGET --prefix="$PREFIX" --disable-nls --enable-languages=c --without-headers
make all-gcc -j2
make all-target-libgcc -j2
make install-gcc
make install-target-libgcc

echo "Toolchain built successfully in $PREFIX."
echo "Add to PATH: export PATH=\"$PREFIX/bin:\$PATH\""
