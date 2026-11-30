$NDK_BIN = "$env:LOCALAPPDATA\Android\Sdk\ndk\27.0.12077973\toolchains\llvm\prebuilt\windows-x86_64\bin"

if (-not (Test-Path $NDK_BIN)) {
    Write-Error "Android NDK not found at $NDK_BIN. Update `$NDK_BIN in build.ps1."
    exit 1
}

Write-Host "Building android.hardware.bluetooth@1.0-impl-qti.so (arm64-v8a)..."
& "$NDK_BIN\aarch64-linux-android29-clang++.cmd" -shared -fPIC -O2 -std=c++17 -static-libstdc++ -llog -ldl `
    -o "$PSScriptRoot\android.hardware.bluetooth@1.0-impl-qti.so" "$PSScriptRoot\btusb_hal.cpp"

if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Building probe_btusb & test_fwload..."
& "$NDK_BIN\aarch64-linux-android29-clang.cmd" -O2 -o "$PSScriptRoot\probe_btusb" "$PSScriptRoot\probe_btusb.c"
& "$NDK_BIN\aarch64-linux-android29-clang.cmd" -O2 -o "$PSScriptRoot\test_fwload" "$PSScriptRoot\test_fwload.c"

Write-Host "Build complete!"
