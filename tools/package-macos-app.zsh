#!/bin/zsh
# Packages a GUI build as a macOS app another Mac can run: NAME.app with the build's non-system libraries
# (SDL3, the Vulkan loader) and its MoltenVK in Contents/Frameworks, found through
# @executable_path/../Frameworks, and MoltenVK's manifest in Contents/Resources/vulkan/icd.d, the one
# vk_select_moltenvk chooses before any other MoltenVK on the machine. Signed ad hoc with the GUI's
# entitlements (the hypervisor EL1 needs, the microphone voice devices use), and zipped beside it as
# NAME-VERSION-COMMIT-macos-ARCH.zip.
#   tools/package-macos-app.zsh BUILD_DIR OUT_DIR
# BUILD_DIR is the CMake tree the GUI was built in: its cache names the product and the MoltenVK
# (EMUSYNE_MOLTENVK_ICD). The app is named by the commit the build's --version reports, so a build of a
# dirty checkout is refused; ALLOW_DIRTY=1 packages one anyway.
set -euo pipefail
usage="usage: package-macos-app.zsh BUILD_DIR OUT_DIR"
build=${1:?$usage}; out=${2:?$usage}
build=${build:A}; out=${out:A}
repo=${0:A:h:h}
cache=$build/CMakeCache.txt
[[ -r $cache ]] || { echo "no CMakeCache.txt in $build"; exit 1 }
cached() { sed -n "s/^$1:[A-Z]*=//p" $cache }
name=$(cached EMUSYNE_PRODUCT_NAME); id=$(cached EMUSYNE_PRODUCT_ID)
icd=$(cached EMUSYNE_MOLTENVK_ICD)
# The default product keeps the historic executable name (cmake/EmusyneProduct.cmake).
exe_name=$id; [[ $id == emusyne-emu ]] && exe_name=emusyne-gui
exe=$build/emusyne-gui/$exe_name
[[ -x $exe ]] || { echo "no GUI at $exe"; exit 1 }
[[ -n $icd && -r $icd ]] || { echo "no MoltenVK manifest (EMUSYNE_MOLTENVK_ICD) in $cache"; exit 1 }
stamp=$($exe --version | head -1 | sed -n 's/.*engine [^,]*, \([^;]*\);.*/\1/p')
# The version the build reports (the product's is the engine's; cmake/EmusyneProduct.cmake).
version=$($exe --version | head -1 | sed -n 's/.* engine \([^,]*\), .*/\1/p')
[[ -n $version ]] || { echo "the build reports no version"; exit 1 }
if [[ -z $stamp || $stamp == unknown || $stamp == *-dirty ]] && [[ ${ALLOW_DIRTY:-0} != 1 ]]; then
    echo "the build reports commit '${stamp:-?}': package a build of a clean checkout (or ALLOW_DIRTY=1)"; exit 1
fi
archs=(${(z)$(lipo -archs $exe)})
system() { [[ $1 == /System/* || $1 == /usr/lib/* ]] }
# install_name_tool and codesign, quiet about what this script means to do (the signatures it redoes).
names() {
    local err; err=$(install_name_tool "$@" 2>&1) || { print -r -- $err >&2; return 1 }
    print -r -- $err | grep -v 'invalidate the code signature' >&2 || true
}
sign() {
    local err; err=$(codesign "$@" 2>&1) || { print -r -- $err >&2; return 1 }
    print -r -- $err | grep -v 'replacing existing signature' >&2 || true
}

app=$out/$name.app; C=$app/Contents
mkdir -p $out
rm -rf "${app:?}"
mkdir -p $C/MacOS $C/Frameworks $C/Resources/vulkan/icd.d
cp $exe $C/MacOS/$exe_name
bin=$C/MacOS/$exe_name
cp $repo/emusyne-gui/res/icon/emusyne.icns $C/Resources/emusyne.icns

# The libraries the executable links outside the system's, each into Frameworks as @rpath/NAME. One that
# needs a library of its own outside the system's is not handled: say so.
rpaths=(${(f)"$(otool -l $exe | awk '$1 == "cmd" && $2 == "LC_RPATH" {getline; getline; print $2}')"})
changes=()
for dep in ${(f)"$(otool -L $exe | tail -n +2 | awk '{print $1}')"}; do
    system $dep && continue
    src=$dep
    if [[ $dep == @rpath/* ]]; then
        src=
        for r in $rpaths; do [[ -e $r/${dep#@rpath/} ]] && { src=$r/${dep#@rpath/}; break }; done
        [[ -n $src ]] || { echo "cannot find $dep on the build's rpaths ($rpaths)"; exit 1 }
    fi
    lib=$C/Frameworks/${dep:t}
    cp $src $lib
    chmod u+w $lib
    for sub in ${(f)"$(otool -L $lib | tail -n +2 | awk '{print $1}')"}; do
        system $sub || [[ ${sub:t} == ${dep:t} ]] || { echo "${dep:t} needs $sub: not handled"; exit 1 }
    done
    names -id @rpath/${dep:t} $lib
    changes+=(-change $dep @rpath/${dep:t})
done
for r in $rpaths; do changes+=(-delete_rpath $r); done
names $changes -add_rpath @executable_path/../Frameworks $bin

# MoltenVK, cut to the executable's architectures, and its manifest pointing at it.
mvk=$(plutil -extract ICD.library_path raw -o - $icd)
[[ $mvk == /* ]] || mvk=${icd:h}/$mvk
mvk_api=$(plutil -extract ICD.api_version raw -o - $icd)
if [[ $(lipo -archs $mvk) == ${archs[*]} ]]; then
    cp $mvk $C/Frameworks/libMoltenVK.dylib
elif (( ${#archs} == 1 )); then
    lipo $mvk -thin ${archs[1]} -output $C/Frameworks/libMoltenVK.dylib
else
    extract=(); for a in $archs; do extract+=(-extract $a); done
    lipo $mvk $extract -output $C/Frameworks/libMoltenVK.dylib
fi
chmod u+w $C/Frameworks/libMoltenVK.dylib
names -id @rpath/libMoltenVK.dylib $C/Frameworks/libMoltenVK.dylib
cat > $C/Resources/vulkan/icd.d/MoltenVK_icd.json <<EOF
{
    "file_format_version" : "1.0.0",
    "ICD": {
        "library_path": "../../../Frameworks/libMoltenVK.dylib",
        "api_version" : "$mvk_api",
        "is_portability_driver" : true
    }
}
EOF

# The bundle identifier is the product id's (letters, digits, '-' and '.'); the minimum macOS is the
# build's. NSMotionUsageDescription lets the GUI's head tracking ask for Motion & Fitness access;
# NSMicrophoneUsageDescription lets a voice device (the Xbox Communicator) ask for the microphone, which
# macOS refuses an app without it by ending the app.
bundle_id=dev.emusyne.${id//_/-}
minos=$(vtool -show-build $exe | awk '$1 == "minos" {print $2; exit}')
# The libraries brought in may need a newer macOS than the executable (Homebrew's are built for the macOS they
# were bottled on): the app's minimum is the newest of them.
for lib in $C/Frameworks/*.dylib; do
    need=$(vtool -show-build $lib | awk '$1 == "minos" {print $2; exit}')
    [[ -n $need ]] && [[ $(printf '%s\n%s\n' $minos $need | sort -V | tail -1) == $need ]] && minos=$need
done
cat > $C/Info.plist <<EOF
<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
	<key>CFBundleDisplayName</key>
	<string>$name</string>
	<key>CFBundleExecutable</key>
	<string>$exe_name</string>
	<key>CFBundleIconFile</key>
	<string>emusyne</string>
	<key>CFBundleIdentifier</key>
	<string>$bundle_id</string>
	<key>CFBundleName</key>
	<string>$name</string>
	<key>CFBundlePackageType</key>
	<string>APPL</string>
	<key>CFBundleShortVersionString</key>
	<string>$version</string>
	<key>CFBundleVersion</key>
	<string>$version</string>
	<key>LSApplicationCategoryType</key>
	<string>public.app-category.games</string>
	<key>LSMinimumSystemVersion</key>
	<string>$minos</string>
	<key>NSHighResolutionCapable</key>
	<true/>
	<key>NSMicrophoneUsageDescription</key>
	<string>$name passes your microphone to a game's voice headset (the Xbox Communicator) while one is plugged in.</string>
	<key>NSMotionUsageDescription</key>
	<string>$name follows your head with your AirPods' motion sensors, so a game's spatial sound stays at the screen as you turn.</string>
</dict>
</plist>
EOF
plutil -lint -s $C/Info.plist

# The libraries first, then the app. The designated requirement names the identifier rather than the
# build's hash, so macOS keeps the Motion & Fitness answer from one version to the next.
for lib in $C/Frameworks/*.dylib; do sign --force --sign - $lib; done
sign --force --sign - --identifier $bundle_id -r="designated => identifier \"$bundle_id\"" \
    --entitlements $repo/emusyne-gui/res/macos/emusyne-gui.entitlements $app
codesign -v --strict --deep $app
codesign -d --entitlements - $app 2> /dev/null | grep -q com.apple.security.hypervisor || { echo "hypervisor entitlement missing"; exit 1 }
codesign -d --entitlements - $app 2> /dev/null | grep -q com.apple.security.device.audio-input || { echo "microphone entitlement missing"; exit 1 }

# The app must start on its own libraries alone: every library dyld loads for --version is the system's
# or the bundle's.
foreign=()
for loaded in ${(f)"$(DYLD_PRINT_LIBRARIES=1 $bin --version 2>&1 > /dev/null | sed -n 's/^dyld\[[0-9]*\]: <[^>]*> //p')"}; do
    [[ $loaded == $app/* ]] || system $loaded || foreign+=($loaded)
done
(( ${#foreign} == 0 )) || { echo "the app loads libraries from outside itself:"; print -l -- $foreign; exit 1 }

zip=$out/${name// /-}-$version-$stamp-macos-${(j:-:)archs}.zip
rm -f $zip
ditto -c -k --keepParent $app $zip
echo "$app ($exe_name, $stamp, macOS $minos+, ${(j: :)archs})"
echo "$zip ($(( $(stat -f %z $zip) / 1048576 )) MB)"
