# Builds Twin Snakes Recomp for Android (arm64-v8a) and packs a signed APK, without Gradle: the NDK's CMake
# toolchain compiles libmain.so (the program with SDL and Dawn linked in), the SDK's build tools
# do the rest (javac + d8 for SDL's, Aurora's and the port's Java classes, aapt2 for the manifest
# and icons, zipalign, apksigner).
#   pwsh -File tools/build_android.ps1 [-RP5] [-Tuning baseline|o3|a77|a77-thinlto]
#       [-Disc <rvz|iso>] [-HostRecomp <mgsrecomp>]
#       [-VersionName 1.0.0] [-VersionCode 1] [-Out build\TwinSnakesRecomp-android-arm64.apk] [-Keystore <jks>] [-Configure]
# Needs: the Android SDK (ANDROID_HOME, else %LOCALAPPDATA%\Android\Sdk) with an NDK, build-tools,
# platforms;android-35 and its CMake; a JDK 17+ (JAVA_HOME, else Android Studio's); Python 3 (zip
# and notices). The recompiler runs on this machine: tools/build.ps1 or tools/build_linux.sh
# (target mgsrecomp) builds one.
# Signing: -Keystore, its password in <keystore without .jks>.password.txt; by default
# %USERPROFILE%\.android\mgssnakes-release.jks, created on first use. Keep that file: Android
# installs an update only when it is signed with the same key.
param(
    [string]$Disc = "",
    [string]$HostRecomp = "",
    [string]$VersionName = "",
    [int]$VersionCode = 1,
    [string]$Out = "",
    [string]$Keystore = "",
    [string]$BuildDir = "",
    [string]$Config = "RelWithDebInfo",
    [switch]$RP5,
    [ValidateSet("", "baseline", "o3", "a77", "a77-thinlto")]
    [string]$Tuning = "",
    [string]$Env = "",   # "R2_WATCHDOG=5;R2_IRQ_LOG=1": environment for the app (SDL's SDL_ENV.* meta-data; debugging)
    [switch]$Configure,
    [switch]$ConfigureOnly,  # verify the toolchain and fetch dependencies without a disc
    [switch]$Debuggable  # test builds: the launch intent's R2_* extras become environment variables
)
$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
$windowsHost = $env:OS -eq "Windows_NT"
$exeSuffix = if ($windowsHost) { ".exe" } else { "" }
$scriptSuffix = if ($windowsHost) { ".bat" } else { "" }
$ndkHost = if ($windowsHost) { "windows-x86_64" } elseif ($IsMacOS) { "darwin-x86_64" } else { "linux-x86_64" }
if (-not $Tuning) { $Tuning = if ($RP5) { "a77" } else { "baseline" } }
$rp5Option = if ($RP5) { "ON" } else { "OFF" }
$buildName = if ($RP5) { "android-rp5-$Tuning" } elseif ($Tuning -eq "baseline") { "android" } else { "android-$Tuning" }
$build = if ($BuildDir) { $BuildDir } else { Join-Path $root "build/$buildName" }
if (-not $Out) {
    $apkName = if ($RP5 -and $Tuning -eq "a77") { "TwinSnakesRecomp-rp5-performance.apk" }
               elseif ($RP5) { "TwinSnakesRecomp-rp5-$Tuning.apk" }
               elseif ($Tuning -ne "baseline") { "TwinSnakesRecomp-android-$Tuning.apk" }
               else { "TwinSnakesRecomp-android-arm64.apk" }
    $Out = Join-Path $root "build/$apkName"
}
if (-not $VersionName) { $VersionName = if ($RP5) { (Get-Content -Raw "$root/VERSION").Trim() } else { "1.0.0" } }
$minSdk = 29      # Android 10
$targetSdk = 35

function Newest([string]$dir) {
    Get-ChildItem $dir -Directory -ErrorAction SilentlyContinue |
        Where-Object { $_.Name -match '^\d+(\.\d+)*$' } |
        Sort-Object { [version]($_.Name + $(if ($_.Name -notmatch '\.') { '.0' } else { '' })) } |
        Select-Object -Last 1
}
function Run([string]$exe, [string[]]$a) {
    & $exe @a
    if ($LASTEXITCODE) { throw "$(Split-Path -Leaf $exe) failed ($LASTEXITCODE)" }
}

# --- tools ------------------------------------------------------------------------------------
$sdk = @($env:ANDROID_HOME, $env:ANDROID_SDK_ROOT, "$env:LOCALAPPDATA/Android/Sdk") | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $sdk) { throw "Android SDK not found (set ANDROID_HOME)" }
$ndk = if ($env:ANDROID_NDK_HOME -and (Test-Path $env:ANDROID_NDK_HOME)) { $env:ANDROID_NDK_HOME } else { (Newest "$sdk/ndk").FullName }
if (-not $ndk) { throw "no NDK in $sdk\ndk (sdkmanager `"ndk;27.3.13750724`")" }
$bt = (Newest "$sdk/build-tools").FullName
if (-not $bt) { throw "no build-tools in $sdk" }
$androidJar = "$sdk/platforms/android-$targetSdk/android.jar"
if (-not (Test-Path $androidJar)) { throw "missing $androidJar (sdkmanager `"platforms;android-$targetSdk`")" }
$sdkCmake = (Newest "$sdk/cmake").FullName
$cmake = (Get-Command cmake -ErrorAction SilentlyContinue).Source
$ninja = (Get-Command ninja -ErrorAction SilentlyContinue).Source
if (-not $cmake -and $sdkCmake) { $cmake = "$sdkCmake/bin/cmake$exeSuffix" }
if (-not $ninja -and $sdkCmake) { $ninja = "$sdkCmake/bin/ninja$exeSuffix" }
if (-not $cmake -or -not $ninja) { throw "CMake 3.25+ and Ninja are required" }
$jdk = @($env:JAVA_HOME, "$env:ProgramFiles/Android/Android Studio/jbr") | Where-Object { $_ -and (Test-Path "$_/bin/javac$exeSuffix") } | Select-Object -First 1
if (-not $jdk) { throw "no JDK (set JAVA_HOME)" }
$python = (Get-Command python3, python -ErrorAction SilentlyContinue | Select-Object -First 1).Source
if (-not $python) { throw "python not found" }
if (-not $HostRecomp) {
    # the newest one built (an older one, e.g. the last release's, writes game code the runtime no
    # longer links with: g_fnFlags / g_funcRange came with the mods)
    $HostRecomp = Get-ChildItem "$root/build/release-win/mgsrecomp$exeSuffix", "$root/build/windows/mgsrecomp$exeSuffix",
        "$root/build/linux/mgsrecomp$exeSuffix" -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime | Select-Object -Last 1 | ForEach-Object { $_.FullName }
}
if (-not $HostRecomp -or -not (Test-Path $HostRecomp -PathType Leaf)) { throw "build the host mgsrecomp and pass its path with -HostRecomp" }
$HostRecomp = (Resolve-Path $HostRecomp).Path
Write-Host "NDK $ndk, build-tools $bt, JDK $jdk, RP5 $rp5Option, tuning $Tuning"

# --- Aurora's patches (as tools\build.ps1) ----------------------------------------------------
if (-not (Test-Path "$root/extern/aurora/CMakeLists.txt") -or -not (Test-Path "$root/extern/rcheevos/include/rc_client.h")) {
    Run "git" @("-C", $root, "submodule", "update", "--init", "--recursive")
}
$auroraClean = -not (git -C "$root/extern/aurora" status --porcelain --untracked-files=no)
foreach ($patch in Get-ChildItem "$root/patches/aurora/*.patch" | Sort-Object Name) {
    if (-not $auroraClean) {
        git -C "$root/extern/aurora" apply --reverse --check $patch.FullName 2>$null
        if ($LASTEXITCODE -eq 0) { continue }
    }
    git -C "$root/extern/aurora" apply $patch.FullName 2>$null
    if ($LASTEXITCODE -eq 0) { Write-Host "applied $($patch.Name)"; continue }
    if ($auroraClean) { throw "could not apply $($patch.Name) to extern/aurora" }
    Write-Host "note: $($patch.Name) neither applies nor reverses on the modified extern/aurora (assumed applied)"
}

# --- libmain.so -------------------------------------------------------------------------------
if ($Disc) { $Disc = (Resolve-Path $Disc).Path; $Configure = $true }
if (Test-Path "$build/CMakeCache.txt") {
    $existing = Get-Content "$build/CMakeCache.txt"
    if ("R2_ANDROID_RP5:BOOL=$rp5Option" -cnotin $existing -or "R2_ANDROID_TUNING:STRING=$Tuning" -cnotin $existing -or
        "CMAKE_BUILD_TYPE:STRING=$Config" -cnotin $existing -or "R2_HOST_RECOMP:FILEPATH=$($HostRecomp.Replace('\', '/'))" -cnotin $existing) {
        $Configure = $true
    }
}
if ($Configure -or $ConfigureOnly -or -not (Test-Path "$build/build.ninja")) {
    $a = @("-S", $root, "-B", $build, "-G", "Ninja", "-DCMAKE_MAKE_PROGRAM=$ninja", "-DCMAKE_BUILD_TYPE=$Config",
        "-DCMAKE_TOOLCHAIN_FILE=$ndk/build/cmake/android.toolchain.cmake", "-DANDROID_ABI=arm64-v8a",
        "-DANDROID_PLATFORM=android-$minSdk", "-DANDROID_STL=c++_static", "-DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=ON",
        # NDK r27's libc++ has std::jthread / std::stop_token, which Aurora uses, only as
        # experimental, and no std::atomic_ref (android/compat/libcxx_compat.h)
        "-DCMAKE_CXX_FLAGS=-fexperimental-library -include `"$($root.Replace('\', '/'))/android/compat/libcxx_compat.h`"",
        "-DR2_HOST_RECOMP=$HostRecomp", "-DAURORA_SDL3_PROVIDER=vendor", "-DAURORA_SDL3_LINKAGE=static",
        "-DAURORA_DAWN_PROVIDER=auto", "-DAURORA_DAWN_LINKAGE=static",
        "-DR2_ANDROID_RP5=$rp5Option", "-DR2_ANDROID_TUNING=$Tuning")
    if ($Disc) { $a += "-DR2_DOL=$Disc" }
    Run $cmake $a
}
if ($ConfigureOnly) { return }
Run $cmake @("--build", $build, "--target", "mgs_snakes")
$so = "$build/libmain.so"
if (-not (Test-Path $so)) { throw "no $so" }

# --- APK ----------------------------------------------------------------------------------------
$stage = "$build/apk"
if (Test-Path $stage) { Remove-Item -Recurse -Force $stage }
New-Item -ItemType Directory -Force "$stage/classes", "$stage/dex", "$stage/lib/arm64-v8a", "$stage/assets" | Out-Null

# native code: debug info stripped (the dynamic symbols stay for crash call stacks; the
# unstripped $so is the one to symbolize with)
Run "$ndk/toolchains/llvm/prebuilt/$ndkHost/bin/llvm-strip$exeSuffix" @("--strip-debug", "-o", "$stage/lib/arm64-v8a/libmain.so", $so)

# Java: SDL's activity (the copy matching the SDL built in), Aurora's surface, the port's activity
$cache = Get-Content "$build/CMakeCache.txt"
$sdlJava = ($cache | Select-String '^AURORA_SDL3_JAVA_SOURCE_DIR:INTERNAL=(.*)$').Matches[0].Groups[1].Value
$auroraJava = ($cache | Select-String '^AURORA_ANDROID_JAVA_SOURCE_DIR:INTERNAL=(.*)$').Matches[0].Groups[1].Value
$sources = @(Get-ChildItem -Recurse -Filter *.java $sdlJava, $auroraJava, "$root/android/java" | ForEach-Object {
    '"' + $_.FullName.Replace('\', '/') + '"'
})
[IO.File]::WriteAllLines([IO.Path]::GetFullPath("$stage/sources.txt"), $sources)
Run "$jdk/bin/javac$exeSuffix" @("-source", "11", "-target", "11", "-Xlint:-options", "-nowarn", "-encoding", "UTF-8",
    "-classpath", $androidJar, "-d", "$stage/classes", "@$stage/sources.txt")
Run "$jdk/bin/jar$exeSuffix" @("cf", "$stage/classes.jar", "-C", "$stage/classes", ".")
Run "$bt/d8$scriptSuffix" @("--release", "--min-api", "$minSdk", "--lib", $androidJar, "--output", "$stage/dex", "$stage/classes.jar")

# assets: the licenses
Copy-Item "$root/LICENSE" "$stage/assets/LICENSE.txt"
Run $python @("$root/tools/third_party_notices.py", $build, "$stage/assets/THIRD_PARTY_NOTICES.txt")

# manifest (-Env: environment variables SDL sets before the program starts), resources, assets
$manifest = "$root/android/AndroidManifest.xml"
$manifestPackage = @()
if ($Env -or $Debuggable -or $RP5) {
    $text = Get-Content -Raw $manifest
    if ($RP5) {
        # Keep the test app and its signing key independent of an installed release.
        $manifestPackage = @("--rename-manifest-package", "io.github.gminustwo.mgssnakes.rp5")
        $text = $text.Replace('android:label="@string/app_name"', 'android:label="Twin Snakes Recomp RP5"')
        $text = $text.Replace('android:name=".TwinSnakesRecompActivity"', 'android:name="io.github.gminustwo.mgssnakes.TwinSnakesRecompActivity"')
        $text = $text.Replace('android:name=".RestartActivity"', 'android:name="io.github.gminustwo.mgssnakes.RestartActivity"')
    }
    if ($Env) {
        $meta = ($Env -split ';' | Where-Object { $_ -match '^([^=]+)=(.*)$' } | ForEach-Object {
            $key = [Security.SecurityElement]::Escape($Matches[1])
            $value = [Security.SecurityElement]::Escape($Matches[2])
            "        <meta-data android:name=`"SDL_ENV.$key`" android:value=`"$value`" />" }) -join "`n"
        $text = $text.Replace("    </application>", "$meta`n    </application>")
        Write-Host "app environment: $Env"
    }
    if ($Debuggable) {
        $text = $text -replace '<application(\r?\n)', "<application`$1        android:debuggable=`"true`"`$1"
        if ($text -notmatch 'android:debuggable') { throw "could not mark the manifest debuggable" }
        Write-Host "debuggable test build"
    }
    $text | Set-Content -Encoding utf8 "$stage/AndroidManifest.xml"
    $manifest = "$stage/AndroidManifest.xml"
}
Run "$bt/aapt2$exeSuffix" @("compile", "--dir", "$root/android/res", "-o", "$stage/res.zip")
$aaptArgs = @("link", "-o", "$stage/base.apk", "-I", $androidJar, "--manifest", $manifest,
    "--min-sdk-version", "$minSdk", "--target-sdk-version", "$targetSdk", "--version-code", "$VersionCode",
    "--version-name", $VersionName, "-A", "$stage/assets", "$stage/res.zip")
Run "$bt/aapt2$exeSuffix" ($aaptArgs + $manifestPackage)

# classes.dex and the library into it (Python's zipfile appends without touching aapt2's entries)
$zipScript = @'
import sys, zipfile
apk, dex, so = sys.argv[1:4]
with zipfile.ZipFile(apk, "a", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
    z.write(dex, "classes.dex")
    z.write(so, "lib/arm64-v8a/libmain.so")
'@
$zipScript | Set-Content -Encoding ascii "$stage/addfiles.py"
Run $python @("-I", "$stage/addfiles.py", "$stage/base.apk", "$stage/dex/classes.dex", "$stage/lib/arm64-v8a/libmain.so")
Run "$bt/zipalign$exeSuffix" @("-f", "-p", "4", "$stage/base.apk", "$stage/aligned.apk")

# signing
if (-not $Keystore) {
    $keyName = if ($RP5) { "mgssnakes-rp5-test.jks" } else { "mgssnakes-release.jks" }
    $profileDir = [Environment]::GetFolderPath([Environment+SpecialFolder]::UserProfile)
    $Keystore = "$profileDir/.android/$keyName"
}
$pwFile = [IO.Path]::ChangeExtension($Keystore, ".password.txt")
if (-not (Test-Path $Keystore)) {
    New-Item -ItemType Directory -Force ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($Keystore))) | Out-Null
    if (-not (Test-Path $pwFile)) {
        $bytes = New-Object byte[] 24
        [Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($bytes)
        [Convert]::ToBase64String($bytes).Replace('/', '_').Replace('+', '-') | Set-Content -NoNewline -Encoding ascii $pwFile
        if (-not $windowsHost) { Run "chmod" @("600", $pwFile) }
    }
    Write-Host "creating the signing key $Keystore (password in $pwFile; keep both)"
    Run "$jdk/bin/keytool$exeSuffix" @("-genkeypair", "-keystore", $Keystore, "-alias", "mgssnakes", "-keyalg", "RSA", "-keysize", "4096",
        "-validity", "36500", "-dname", "CN=Twin Snakes Recomp", "-storepass:file", $pwFile, "-keypass:file", $pwFile)
    if (-not $windowsHost) { Run "chmod" @("600", $Keystore) }
}
if (-not (Test-Path $pwFile)) { throw "no password file $pwFile for $Keystore" }
# (the key's password is the store's: PKCS12, as keytool makes it)
New-Item -ItemType Directory -Force ([IO.Path]::GetDirectoryName([IO.Path]::GetFullPath($Out))) | Out-Null
Run "$bt/apksigner$scriptSuffix" @("sign", "--ks", $Keystore, "--ks-key-alias", "mgssnakes", "--ks-pass", "file:$pwFile",
    "--out", "$stage/signed.apk", "$stage/aligned.apk")
Run "$bt/apksigner$scriptSuffix" @("verify", "$stage/signed.apk")
Move-Item -LiteralPath "$stage/signed.apk" -Destination $Out -Force
"{0}: {1:N0} MB (version {2}, code {3})" -f $Out, ((Get-Item $Out).Length / 1MB), $VersionName, $VersionCode
