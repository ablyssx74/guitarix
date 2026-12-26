#!/bin/sh
# Builds guitarix-vitruvian_<version>_amd64.deb, into the folder given (default: trunk/). From trunk/, first:
#   ./waf configure --vitruvian --prefix=/usr/lib/guitarix-vitruvian --no-avahi --no-bluez --no-nsm --no-lv2 --no-faust \
#       --includeresampler --includeconvolver --disable-nls --install-roboto-font \
#       --fontdir=/usr/share/fonts/truetype/guitarix-vitruvian --no-font-cache-update --no-desktop-update \
#       --ldflags=-Wl,-rpath,/usr/lib/guitarix-vitruvian/lib
#   ./waf build
# Needs the trixie development packages of gtk3, gtkmm3, lilv, lv2, lrdf, boost (iostreams, system, thread), sndfile, fftw,
# curl, eigen3, asound, and gperf, sassc, ladspa-sdk, intltool; vos-dev; the NAM and RTNeural submodules (and NAM's eigen).
set -e
trunk=$(cd "$(dirname "$0")/../.." && pwd)
out=$(cd "${1:-$trunk}" && pwd)
version=0.47.0-3
name=guitarix-vitruvian   # Debian has a "guitarix" of its own: none of its names or folders are used
here=$trunk/src/vitruvian
work=$(mktemp -d)
root="$work/root"
doc="$root/usr/share/doc/$name"
mkdir -p "$root/DEBIAN" "$root/system/apps" "$root/system/data/deskbar/menu/Applications" "$root/usr/bin" \
	"$root/usr/share/$name" "$doc" "$work/deps/debian"
chmod 755 "$root"
(cd "$trunk" && ./waf install --destdir="$root" > "$work/install.log")
rm -rf "$root/usr/lib/$name/share/metainfo" "$root/usr/lib/$name/share/applications"
strip "$root/usr/lib/$name/bin/guitarix" "$root/usr/lib/$name/lib/"*.so.0.1

rc -o "$work/guitarix.rsrc" "$trunk/src/haiku/guitarix.rdef"
g++ -O2 -Wall -Wno-multichar $(pkg-config --cflags vos) "$here/launcher.cpp" -o "$root/system/apps/Guitarix" \
	$(pkg-config --libs vos) -lbe
strip "$root/system/apps/Guitarix"
xres -o "$root/system/apps/Guitarix" "$work/guitarix.rsrc"
ln -s ../../../../apps/Guitarix "$root/system/data/deskbar/menu/Applications/Guitarix"
install -m 755 "$here/guitarix-vitruvian" "$root/usr/bin/guitarix-vitruvian"
install -m 644 "$trunk/src/haiku/icon/guitarix.hvif" "$root/usr/share/$name/guitarix.hvif"
install -m 644 "$trunk/COPYING" "$doc/copyright"
install -m 644 "$trunk/changelog" "$doc/changelog"

# regular V\OS only: the stateless one runs no maintainer scripts, vos-bundle sets a /system program's attributes itself
cat > "$root/DEBIAN/postinst" <<'END'
#!/bin/sh
resattr -O -o /system/apps/Guitarix /system/apps/Guitarix 2>/dev/null || true
mimeset -f /system/apps/Guitarix 2>/dev/null || true
END
chmod 755 "$root/DEBIAN/postinst"

: > "$work/deps/debian/control"
libs=$(cd "$work/deps" && dpkg-shlibdeps --ignore-missing-info -l"$root/usr/lib/$name/lib" -O \
	"$root/usr/lib/$name/bin/guitarix" "$root/usr/lib/$name/lib/"*.so.0.1 2>/dev/null |
	sed -n 's/^shlibs:Depends=//p' | tr ',' '\n' | sed 's/^ *//' | grep -v -E '^vos( |-|$)' | paste -sd, - | sed 's/,/, /g')
[ -n "$libs" ] || { echo "no library dependencies found" >&2; exit 1; }
cat > "$root/DEBIAN/control" <<EOC
Package: $name
Version: $version
Architecture: amd64
Maintainer: ablyssx74 <noreply@users.noreply.github.com>
Depends: vos (>= 0.7.0+git250), vos (<< 0.8~), pipewire, haiway, $libs
Installed-Size: $(du -sk "$root" | cut -f1)
Section: sound
Priority: optional
Homepage: https://github.com/ablyssx74/guitarix
Description: Guitarix, a virtual guitar amplifier and effects processor, for V\\OS
 The Haiku port of Guitarix 0.47.0: amps, cabinets, effects, neural amp models and convolution, with its sound
 through PipeWire, MIDI through the ALSA sequencer and its window on HaiWay.
EOC
dpkg-deb --root-owner-group --build "$root" "$out/${name}_${version}_amd64.deb"
rm -rf "$work"
