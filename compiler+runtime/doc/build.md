# Building jank
Before building jank, consider just installing the latest binary package
instead. You can find details for that
[here](https://book.jank-lang.org/getting-started/01-installation.html).

jank requires LLVM 22. If you don't have access to this, we have a script to
compile it from source. See the section on compiling Clang/LLVM below.

## Dependencies
For Debian-based distros, this should be all you need:

```bash
sudo apt-get install -y curl git git-lfs build-essential entr libssl-dev libdouble-conversion-dev pkg-config ninja-build cmake zlib1g-dev libffi-dev libbz2-dev gcc g++ libboost-all-dev libstdc++-16-dev
```

For Arch:

```bash
sudo pacman -S gcc git git-lfs pkg-config cmake ninja make python3 libffi entr libxml2 libedit boost
```

For Nix:

Simply enter the provided development shell which provides all necessary dependencies before compiling jank itself.

```
# Run this in the jank repo after cloning.
nix develop ".#"
```

This will automatically compile Clang/LLVM, so you can skip directly to compiling jank.

For macOS:

```bash
brew install curl git git-lfs entr double-conversion pkg-config ninja python cmake gnupg zlib boost

# Ensure you have this set up in your shell.
export SDKROOT=$(xcrun --sdk macosx --show-sdk-path)

# The output of installing LLVM via homebrew will also guide you to set this up:
export PATH="/opt/homebrew/opt/llvm/bin:${PATH}"
export LDFLAGS="-L/opt/homebrew/opt/llvm/lib ${LDFLAGS}"
export CPPFLAGS="-I/opt/homebrew/opt/llvm/include ${CPPFLAGS}"
```

For Windows:

Building is supported via [MSYS2](https://www.msys2.org/) using the **CLANG64** toolchain.

Install MSYS2, open the **CLANG64** shell, and install dependencies:

```bash
pacman -S mingw-w64-clang-x86_64-git-lfs mingw-w64-clang-x86_64-cmake mingw-w64-clang-x86_64-libffi mingw-w64-clang-x86_64-libzip mingw-w64-clang-x86_64-boost
```
> Note: The CLANG64 shell is required, all commands should be run within it.

Clone the repo as follows:

```bash
git clone --recurse-submodules https://github.com/jank-lang/jank.git

# If you didn't recurse submodules when cloning, you'll need to run this.
git submodule update --init --recursive --jobs 8
```

## Compiling Clang/LLVM
This can take an hour or two, depending on your machine. Building jank itself
should take a minute or two.

```
cd compiler+runtime
mkdir -p build
export CC=clang; export CXX=clang++;
./bin/build-clang
export CC=$PWD/build/llvm-install/usr/local/bin/clang; export CXX=$PWD/build/llvm-install/usr/local/bin/clang++
```

Now configure and build jank as normal, but pass `-Djank_local_clang=on` when you configure.

For Windows:

Run the same commands from the [MSYS2](https://www.msys2.org/) CLANG64 shell, but use the `bin/build-clang-msys2` script instead.

```
cd compiler+runtime
mkdir -p build
export CC=clang; export CXX=clang++;
./bin/build-clang-msys2
```

Install the built toolchain into the environment, which will replace the existing LLVM installation.

```bash
./bin/build-clang-msys2 -i
```

## Compiling jank
### Release
A typical release build just needs the following:

```bash
cd compiler+runtime
./bin/configure -GNinja -DCMAKE_BUILD_TYPE=Release
./bin/compile
```

### Debug
To make a debug build, specify the build type when configuring.

```bash
cd compiler+runtime
./bin/configure -GNinja -DCMAKE_BUILD_TYPE=Debug -Djank_test=on
./bin/compile

# When developing, continuously run the tests locally.
./bin/watch ./bin/test
```

### iOS simulator

iOS does not allow JIT compilation, so the jank compiler and repl cannot run on device. Instead you can build jank's static runtime `libjank-static-runtime.a` which you link into an iOS app together with your AOT compiled jank code. That will give you clojure.core and the rest of the runtime but no compiler and no Clang/LLVM.

The core libraries are compiled by a jank built on a host Mac, so first do a normal build as described above. Then configure a second build directory for the simulator, pointing `jank_host_compiler` at the jank you just built.

```bash
cd compiler+runtime
cmake -S . -B build-iossim -GNinja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphonesimulator \
  -DCMAKE_OSX_DEPLOYMENT_TARGET=27.2 \
  -DCMAKE_C_COMPILER=$(xcrun -f clang) \
  -DCMAKE_CXX_COMPILER=$(xcrun -f clang++) \
  -Djank_host_compiler=$PWD/build/jank-phase-1 \
  -DCMAKE_FIND_ROOT_PATH=/opt/homebrew
ninja -C build-iossim
```

A few notes
* `CMAKE_SYSTEM_NAME=iOS` will automatically set `jank_runtime_only`.
* If `CMAKE_OSX_DEPLOYMENT_TARGET` is not set it will fallback to the SDK version.
* `CMAKE_FIND_ROOT_PATH` helps CMake find Homebrew's Boost headers.

# Run jank
To run jank's repl do
```bash
cd compiler+runtime
./build/jank repl
```

## Packaging
There's also a script for installing jank and all its necessary dependencies.
Note that this includes a lot of header files, which are necessary for jank's
JIT compilation.

```bash
cd compiler+runtime
./bin/configure -GNinja -DCMAKE_BUILD_TYPE=Release
DESTDIR=inst ./bin/install
```
