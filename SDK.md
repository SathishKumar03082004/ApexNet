# ApexNet SDK

The native client SDK speaks the same authenticated v7 wire format as the
dedicated server. The C ABI is version 1 and is available in
[apexnet.h](include/apexnet/apexnet.h).

## Build and install

Windows uses Winsock and CNG by default. Linux and macOS use POSIX sockets
and OpenSSL Crypto. Build with a C++17 toolchain and CMake. On Linux and macOS,
install the OpenSSL development package first.
Set `OPENSSL_ROOT_DIR` when OpenSSL is installed outside CMake's default paths.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
cmake --install build --prefix build/sdk-dist
```

For MinGW on Windows, add `-G "MinGW Makefiles"` to the configure command.
For a multi-config generator, build and install with `--config Release`.
Desktop and Android builds default to both SDK libraries. iOS defaults to
the static library. The `APEXNET_BUILD_STATIC`, `APEXNET_BUILD_SHARED`, and
`APEXNET_BUILD_DEMO` options select which artifacts to build.

The install includes the headers, CMake package, language bindings, and
examples. Point the consumer's `CMAKE_PREFIX_PATH` at the install prefix.
Enable C and C++ in the consuming project when linking the static library.

```cmake
find_package(ApexNet 1 CONFIG REQUIRED)
target_link_libraries(my_game PRIVATE ApexNet::shared) # or ApexNet::static
```

Shared consumers load `apexnet.dll`, `libapexnet.so`, or `libapexnet.dylib`.
Make the binary and its platform dependencies available on the native
library search path.

## C-compatible API

Create the client with a server address, port, account, and 64-digit hex key.
Call `apexnet_client_pump` from the owning application thread to advance the
handshake, gameplay, and automatic recovery without blocking the game loop.
The API provides movement input, replicated entities and variables, reliable
RPCs, application messages, and link statistics. Entity coordinates are
thousandths of a pixel. The SDK predicts the local player's movement and
provides authoritative positions for remote entities.

Check `apexnet_abi_version()` for binding compatibility and
`apexnet_wire_version()` for the transport version. For a graceful shutdown,
call `apexnet_client_disconnect` and pump until the status is
`APEXNET_CLOSED` before destroying the handle.

## Raylib, SFML, and Godot

| Integration | Setup |
| --- | --- |
| Raylib | Configure with `-DAPEXNET_WITH_RAYLIB=ON` and the prefix of a Raylib CMake package. Build and run `apexnet_raylib`. |
| SFML 2.x | Configure with `-DAPEXNET_WITH_SFML=ON` and the prefix of an SFML 2.x release with CMake support. Build and run `apexnet_sfml`. |
| Godot 4 .NET | Copy [ApexNetClient.cs](bindings/csharp/ApexNetClient.cs) and [ApexNetView.cs](examples/godot/ApexNetView.cs) into a C# Godot project. Attach the example to a Node2D and make the shared library discoverable by the editor and exported app. |

Start the dedicated server before running the examples. Raylib and SFML use
WASD and read `APEXNET_SERVER` for the host (default `127.0.0.1`), with port
45000. Godot exposes the host and port in the inspector and reads the default
`ui_left`, `ui_right`, `ui_up`, and `ui_down` actions. All three read
`APEXNET_KEY` and optionally `APEXNET_USER`.

## Python and C#

For Python 3, add `bindings/python` to `PYTHONPATH` and set `APEXNET_LIBRARY`
to the absolute shared library path. The binding uses `ctypes`:

```python
from apexnet import Client, RIGHT

with Client() as client:
    client.set_input(RIGHT)
    # Repeat these calls in the application's update loop.
    client.pump()
    entities = client.entities()
```

For C#, include [ApexNetClient.cs](bindings/csharp/ApexNetClient.cs), use
`new ApexNet.Client(address, port, account, key)`, call `Pump()` from the
update loop, and dispose the client at teardown. The binding uses P/Invoke.
For a statically linked iOS host, define `APEXNET_IOS_STATIC` to resolve
native symbols from `__Internal`.

## Android and iOS

Mobile builds expose the native client SDK to a host app. Supply a build of
OpenSSL Crypto for the matching platform and architecture. Pass account
credentials through the application and pump the client from its update loop.

Android example with the NDK:

```sh
cmake -S . -B build/android-arm64 \
  -DCMAKE_TOOLCHAIN_FILE="$ANDROID_NDK_HOME/build/cmake/android.toolchain.cmake" \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-26 \
  -DANDROID_STL=c++_shared -DOPENSSL_USE_STATIC_LIBS=TRUE \
  -DOPENSSL_ROOT_DIR=/path/to/android-arm64-openssl
cmake --build build/android-arm64
```

Ship `libapexnet.so` and its shared runtime dependencies for the matching
ABI, or link the static target. Declare `INTERNET` in the app manifest.
Build each ABI separately.

iOS examples with Xcode on macOS:

```sh
cmake -S . -B build/ios-device -G Xcode -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphoneos -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DOPENSSL_USE_STATIC_LIBS=TRUE -DOPENSSL_ROOT_DIR=/path/to/iphoneos-openssl
cmake --build build/ios-device --config Release

cmake -S . -B build/ios-simulator -G Xcode -DCMAKE_SYSTEM_NAME=iOS \
  -DCMAKE_OSX_SYSROOT=iphonesimulator -DCMAKE_OSX_ARCHITECTURES=arm64 \
  -DOPENSSL_USE_STATIC_LIBS=TRUE -DOPENSSL_ROOT_DIR=/path/to/simulator-openssl
cmake --build build/ios-simulator --config Release
```

Link the matching `libapexnet_static.a` with OpenSSL Crypto and the C++
runtime. To package device and simulator together, pass both archives and
the `include` directory to `xcodebuild -create-xcframework`. Add a local
network usage description to the host app when connecting to a LAN server.
