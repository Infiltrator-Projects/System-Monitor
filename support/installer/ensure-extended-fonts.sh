#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Establish the complete shared 23-face font catalogue, independently of OS
# installation. The exact binary inventory is pinned to the InfiltratorOS
# commit below; missing faces are SHA-verified before atomic publication.
set -eu
umask 022
if [ "${1:-}" = --installed-manifest ]; then
    cat <<'INSTALLED_FONTS'
142005c2bae39b06f94deba91c8c5a856ab3085431d1995ba83b211f65ba30c1  Daimler CAC/App Regular.ttf
7822a1a38d2dfbf989f48623545f91cbb1fd86afb0461be64fb5a2a40f17fbf7  Daimler CAC/Regular.ttf
51c3c667c99301fabb746aab0f236b9ae03a52cfe3f1523e573d004fbfb91496  Daimler CS/App Demi.ttf
6f71ad48f891ecb65a28bc6badde1907793abea6063d93becce2bfe9403a1fb3  Daimler CS/App Regular.ttf
49ad4b5402299e37a798c19550439378209187e396e1e72ab070cb7ce40f71ee  Daimler CS/Demi.ttf
bbbbfe47a1f354c8b3bdeab25e5c6e226a88526f2bef0084d9d91acede73e4bc  Daimler CS/Regular.ttf
307451161988d8bf28920ba998bd539cd4160bc80a0ba324b5392d24b168cd0d  MB Corpo A/Screen 1 Condensed Regular.ttf
2a3327501598129efa3b9889402acfe81c1506255471100bf642aec46ff66aca  MB Corpo A/Screen 2 Condensed Regular.ttf
419aa3754ba2c0a774650e4c74ace29390f29acaed03a9cf5cb130a180740b28  MB Corpo A/Text Condensed Regular.ttf
db395c845eeec3a2d24dc7879e0c69029368fb4c7390a531369e0c8157ce3e85  MB Corpo A/Title Condensed Regular.ttf
88c6d95ae6cf4864baddb9e73dfd4cb55a30e31357bf1f6b00883831b8c5e05c  MB Corpo A/Title Regular.ttf
fa60d1e7c71bebf2dc755a59657722225dc8943342f33b8d0834cbff0688626d  MB Corpo S/Text Bold.ttf
a9d8106fdcd6f6a052d734a31a94934cfb7bb208b8c75ac01b55d7903a7ae637  MB Corpo S/Text Condensed Bold.ttf
9be33cf05eae1b339c294a58579eafdd90677609ccb0198def34327ebfafec2c  MB Corpo S/Text Condensed Light.ttf
b2cb1c55df3f004f30eb42fc16e8d26802ee788192195c15f5ceb0eb2cab21fa  MB Corpo S/Text Condensed Regular.ttf
3405e0cb2625ee275ad337ecfa961e0361c1e3b135da811ea2185dc61120346a  MB Corpo S/Text Light.ttf
e7f1880e2702fc6a4f3b45ffc8c84cbd3dc723082ea449e25bebe36a35af97fd  MB Corpo S/Text Regular.ttf
b046af5f32cd166643630f4a70876ec2a13403c01f7cd64958d1d43616dc7e9d  MB Corpo S/Title Bold.ttf
06ba3df55e7afa530cb99242e88e6c465f26cd302c3f3ff9e39232a38ae82e5b  MB Corpo S/Title Condensed Bold.ttf
2df6efe6aa337ab2dba5fef37fc27c70e9b86aa3fffd45a61c167b1bb566fe68  MB Corpo S/Title Condensed Light.ttf
8d7636d65b874928878ebc58cc34f8c223367cc2994159762886ff2a76a1f718  MB Corpo S/Title Condensed Regular.ttf
78adc88dcfe9501bb43b13b230d8e4502c004d3b57ea1db4bbfb0f10a3e3dd46  MB Corpo S/Title Light.ttf
d452c95fd1017bfee6ad5c7f9d5378a4b1b77a3e03911f85ed3ce0893f69f9c1  MB Corpo S/Title Regular.ttf
INSTALLED_FONTS
    exit 0
fi

SOURCE_COMMIT="66c17fe9ea3ea9678b4028ffea1862a37d488f79"
ROOT="${INFILTRATR_NATIVE_ROOT:-}"
case "$ROOT" in
    ""|/*) ;;
    *) echo "INFILTRATR_NATIVE_ROOT must be empty or absolute" >&2; exit 2 ;;
esac
SOURCE_DIR="${INFILTRATR_EXTENDED_FONT_SOURCE_DIR:-/usr/lib/infiltratoros/font-seed}"
case "$SOURCE_DIR" in
    /*) ;;
    *) echo "INFILTRATR_EXTENDED_FONT_SOURCE_DIR must be absolute" >&2; exit 2 ;;
esac
native_path() { printf '%s%s\n' "$ROOT" "$1"; }
FONT_DIR="$(native_path /System/Resources/Fonts)"
FONTCONFIG_DIR="$(native_path /etc/fonts/conf.d)"
FONTCONFIG_FILE="$FONTCONFIG_DIR/90-infiltrator-native-fonts.conf"

for directory in "$(native_path /System)" "$(native_path /System/Resources)" "$FONT_DIR"; do
    if [ -L "$directory" ]; then
        echo "Refusing shared font cache through symlink: $directory" >&2
        exit 3
    fi
done
mkdir -p "$FONT_DIR" "$FONTCONFIG_DIR"

font_matches() {
    expected="$1"
    location="$2"
    [ -f "$location" ] && [ ! -L "$location" ] &&
        printf '%s  %s\n' "$expected" "$location" | sha256sum -c - >/dev/null 2>&1
}

native_font_path() {
    case "$1" in
        daimler_cac_app_regular.ttf) printf '%s\n' 'Daimler CAC/App Regular.ttf' ;;
        daimler_cac_regular.ttf) printf '%s\n' 'Daimler CAC/Regular.ttf' ;;
        daimler_cs_app_demi.ttf) printf '%s\n' 'Daimler CS/App Demi.ttf' ;;
        daimler_cs_app_regular.ttf) printf '%s\n' 'Daimler CS/App Regular.ttf' ;;
        daimler_cs_demi.ttf) printf '%s\n' 'Daimler CS/Demi.ttf' ;;
        daimler_cs_regular.ttf) printf '%s\n' 'Daimler CS/Regular.ttf' ;;
        mb_corpo_a_screen_1_cond_regular.ttf) printf '%s\n' 'MB Corpo A/Screen 1 Condensed Regular.ttf' ;;
        mb_corpo_a_screen_2_cond_regular.ttf) printf '%s\n' 'MB Corpo A/Screen 2 Condensed Regular.ttf' ;;
        mb_corpo_a_text_cond_regular.ttf) printf '%s\n' 'MB Corpo A/Text Condensed Regular.ttf' ;;
        mb_corpo_a_title_cond_regular.ttf) printf '%s\n' 'MB Corpo A/Title Condensed Regular.ttf' ;;
        mb_corpo_a_title_regular.ttf) printf '%s\n' 'MB Corpo A/Title Regular.ttf' ;;
        mb_corpo_s_text_bold.ttf) printf '%s\n' 'MB Corpo S/Text Bold.ttf' ;;
        mb_corpo_s_text_cond_bold.ttf) printf '%s\n' 'MB Corpo S/Text Condensed Bold.ttf' ;;
        mb_corpo_s_text_cond_light.ttf) printf '%s\n' 'MB Corpo S/Text Condensed Light.ttf' ;;
        mb_corpo_s_text_cond_regular.ttf) printf '%s\n' 'MB Corpo S/Text Condensed Regular.ttf' ;;
        mb_corpo_s_text_light.ttf) printf '%s\n' 'MB Corpo S/Text Light.ttf' ;;
        mb_corpo_s_text_regular.ttf) printf '%s\n' 'MB Corpo S/Text Regular.ttf' ;;
        mb_corpo_s_title_bold.ttf) printf '%s\n' 'MB Corpo S/Title Bold.ttf' ;;
        mb_corpo_s_title_cond_bold.ttf) printf '%s\n' 'MB Corpo S/Title Condensed Bold.ttf' ;;
        mb_corpo_s_title_cond_light.ttf) printf '%s\n' 'MB Corpo S/Title Condensed Light.ttf' ;;
        mb_corpo_s_title_cond_regular.ttf) printf '%s\n' 'MB Corpo S/Title Condensed Regular.ttf' ;;
        mb_corpo_s_title_light.ttf) printf '%s\n' 'MB Corpo S/Title Light.ttf' ;;
        mb_corpo_s_title_regular.ttf) printf '%s\n' 'MB Corpo S/Title Regular.ttf' ;;
        *) return 1 ;;
    esac
}

pending=""
trap 'if [ -n "$pending" ]; then rm -f -- "$pending"; fi' 0
count=0
while read -r checksum filename; do
    [ -n "$checksum" ] || continue
    case "$filename" in
        mb_corpo_*.ttf|daimler_*.ttf) ;;
        *) echo "Invalid font identity: $filename" >&2; exit 4 ;;
    esac
    case "$filename" in
        */*|*..*) echo "Unsafe font identity: $filename" >&2; exit 4 ;;
    esac
    [ "${#checksum}" -eq 64 ] || exit 4
    case "$checksum" in *[!0-9a-f]*) exit 4 ;; esac
    count=$((count + 1))
    relative=$(native_font_path "$filename") || exit 4
    family="$FONT_DIR/${relative%/*}"
    [ ! -L "$family" ] || exit 4
    mkdir -p -- "$family"
    destination="$FONT_DIR/$relative"
    [ ! -L "$destination" ] || exit 4
    if font_matches "$checksum" "$destination"; then
        continue
    fi
    pending="$FONT_DIR/.$filename.new.$$"
    rm -f -- "$pending"
    local_seed="$SOURCE_DIR/$relative"
    [ -f "$local_seed" ] || local_seed="$SOURCE_DIR/$filename"
    if font_matches "$checksum" "$local_seed"; then
        # InfiltratorOS can seed the cache without another data copy.
        ln -- "$local_seed" "$pending" 2>/dev/null ||
            install -m 0644 -- "$local_seed" "$pending"
    elif command -v curl >/dev/null 2>&1; then
        curl --fail --location --silent --show-error --retry 3 \
            "https://raw.githubusercontent.com/Infiltrator-Projects/InfiltratorOS/$SOURCE_COMMIT/assets/fonts/$filename" \
            --output "$pending"
        chmod 0644 "$pending"
    elif command -v wget >/dev/null 2>&1; then
        wget -qO "$pending" \
            "https://raw.githubusercontent.com/Infiltrator-Projects/InfiltratorOS/$SOURCE_COMMIT/assets/fonts/$filename"
        chmod 0644 "$pending"
    else
        echo "Cannot retrieve missing verified MB/Daimler font: $filename" >&2
        exit 4
    fi
    font_matches "$checksum" "$pending" || {
        echo "SHA-256 mismatch for font: $filename" >&2
        exit 4
    }
    mv -f -- "$pending" "$destination"
    pending=""
done <<'INFILTRATR_FONT_MANIFEST'
142005c2bae39b06f94deba91c8c5a856ab3085431d1995ba83b211f65ba30c1  daimler_cac_app_regular.ttf
7822a1a38d2dfbf989f48623545f91cbb1fd86afb0461be64fb5a2a40f17fbf7  daimler_cac_regular.ttf
51c3c667c99301fabb746aab0f236b9ae03a52cfe3f1523e573d004fbfb91496  daimler_cs_app_demi.ttf
6f71ad48f891ecb65a28bc6badde1907793abea6063d93becce2bfe9403a1fb3  daimler_cs_app_regular.ttf
49ad4b5402299e37a798c19550439378209187e396e1e72ab070cb7ce40f71ee  daimler_cs_demi.ttf
bbbbfe47a1f354c8b3bdeab25e5c6e226a88526f2bef0084d9d91acede73e4bc  daimler_cs_regular.ttf
307451161988d8bf28920ba998bd539cd4160bc80a0ba324b5392d24b168cd0d  mb_corpo_a_screen_1_cond_regular.ttf
2a3327501598129efa3b9889402acfe81c1506255471100bf642aec46ff66aca  mb_corpo_a_screen_2_cond_regular.ttf
419aa3754ba2c0a774650e4c74ace29390f29acaed03a9cf5cb130a180740b28  mb_corpo_a_text_cond_regular.ttf
db395c845eeec3a2d24dc7879e0c69029368fb4c7390a531369e0c8157ce3e85  mb_corpo_a_title_cond_regular.ttf
88c6d95ae6cf4864baddb9e73dfd4cb55a30e31357bf1f6b00883831b8c5e05c  mb_corpo_a_title_regular.ttf
fa60d1e7c71bebf2dc755a59657722225dc8943342f33b8d0834cbff0688626d  mb_corpo_s_text_bold.ttf
a9d8106fdcd6f6a052d734a31a94934cfb7bb208b8c75ac01b55d7903a7ae637  mb_corpo_s_text_cond_bold.ttf
9be33cf05eae1b339c294a58579eafdd90677609ccb0198def34327ebfafec2c  mb_corpo_s_text_cond_light.ttf
b2cb1c55df3f004f30eb42fc16e8d26802ee788192195c15f5ceb0eb2cab21fa  mb_corpo_s_text_cond_regular.ttf
3405e0cb2625ee275ad337ecfa961e0361c1e3b135da811ea2185dc61120346a  mb_corpo_s_text_light.ttf
e7f1880e2702fc6a4f3b45ffc8c84cbd3dc723082ea449e25bebe36a35af97fd  mb_corpo_s_text_regular.ttf
b046af5f32cd166643630f4a70876ec2a13403c01f7cd64958d1d43616dc7e9d  mb_corpo_s_title_bold.ttf
06ba3df55e7afa530cb99242e88e6c465f26cd302c3f3ff9e39232a38ae82e5b  mb_corpo_s_title_cond_bold.ttf
2df6efe6aa337ab2dba5fef37fc27c70e9b86aa3fffd45a61c167b1bb566fe68  mb_corpo_s_title_cond_light.ttf
8d7636d65b874928878ebc58cc34f8c223367cc2994159762886ff2a76a1f718  mb_corpo_s_title_cond_regular.ttf
78adc88dcfe9501bb43b13b230d8e4502c004d3b57ea1db4bbfb0f10a3e3dd46  mb_corpo_s_title_light.ttf
d452c95fd1017bfee6ad5c7f9d5378a4b1b77a3e03911f85ed3ce0893f69f9c1  mb_corpo_s_title_regular.ttf
INFILTRATR_FONT_MANIFEST

[ "$count" -eq 23 ] || {
    echo "Incomplete 23-face InfiltratorOS font manifest" >&2
    exit 4
}
# Keep the same machine-level Fontconfig registration used by the legacy
# three-face bootstrap and the InfiltratorOS seed installer.
config_tmp="$FONTCONFIG_FILE.new.$$"
pending="$config_tmp"
cat > "$config_tmp" <<'INFILTRATR_FONTCONFIG'
<?xml version="1.0"?>
<!DOCTYPE fontconfig SYSTEM "urn:fontconfig:fonts.dtd">
<fontconfig>
  <dir>/System/Resources/Fonts</dir>
</fontconfig>
INFILTRATR_FONTCONFIG
chmod 0644 "$config_tmp"
if [ -f "$FONTCONFIG_FILE" ] && cmp -s "$config_tmp" "$FONTCONFIG_FILE"; then
    rm -f -- "$config_tmp"
else
    mv -f -- "$config_tmp" "$FONTCONFIG_FILE"
fi
pending=""
if [ -z "$ROOT" ] && command -v fc-cache >/dev/null 2>&1; then
    fc-cache -f "$FONT_DIR" >/dev/null 2>&1 || true
fi
