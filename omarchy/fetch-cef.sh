#!/usr/bin/env bash
# Fetch the pinned CEF binary distribution for Qi.
#
# By default, downloads a proprietary-codecs (H.264 / AAC / MSE) minimal build
# for linuxarm64 or linux64 so HTML5 video on X.com, Instagram, Twitch, and other
# sites works out of the box. Pass --spotify (or QI_CEF_SOURCE=spotify) to fetch
# Spotify's upstream CEF build instead (open codecs only: VP8/VP9/AV1/Opus).
#
#   ./fetch-cef.sh                  fetch proprietary-codecs CEF (default)
#   ./fetch-cef.sh --spotify        fetch official Spotify CEF build
#   CEF_VERSION=... ./fetch-cef.sh --spotify
set -euo pipefail

SOURCE="${QI_CEF_SOURCE:-proprietary}"
if [ "${1:-}" = "--spotify" ]; then
  SOURCE="spotify"
fi

case "$(uname -m)" in
  aarch64|arm64) CEF_PLATFORM=linuxarm64 ;;
  x86_64)        CEF_PLATFORM=linux64 ;;
  armv7l)        CEF_PLATFORM=linuxarm ;;
  *) echo "fetch-cef: unsupported arch $(uname -m)" >&2; exit 1 ;;
esac

here="$(cd "$(dirname "$0")" && pwd)"
if [ -n "${QI_CEF_CACHE:-}" ]; then
  cache="$QI_CEF_CACHE"
elif [ -n "${OMAWEB_CEF_CACHE:-}" ]; then
  cache="$OMAWEB_CEF_CACHE"
else
  cache="${XDG_CACHE_HOME:-$HOME/.cache}/qi-cef"
  legacy="${XDG_CACHE_HOME:-$HOME/.cache}/omaweb-cef"
  if [ ! -e "$cache" ] && [ -d "$legacy" ]; then
    mv "$legacy" "$cache"
  fi
fi

mkdir -p "$cache" "$here/third_party"
cache="$(cd "$cache" && pwd)"
cd "$cache"

if [ "$SOURCE" = "proprietary" ] && { [ "$CEF_PLATFORM" = "linuxarm64" ] || [ "$CEF_PLATFORM" = "linux64" ]; }; then
  CEF_VERSION="${CEF_VERSION:-156.0.26+g8ea0c73+chromium-156.0.8078.88}"
  RELEASE_TAG="cef-156.0.26-proprietary-codecs-2"
  name="cef_binary_${CEF_VERSION}_${CEF_PLATFORM}_minimal"
  archive="$name.zip"
  url_name="${archive//+/%2B}"
  url="https://github.com/tobagin/karere/releases/download/${RELEASE_TAG}/${url_name}"
  if [ "$CEF_PLATFORM" = "linuxarm64" ]; then
    expected_sha256="9dd971ca62b3282b8b6b55da6490b5676550e6b6a25039c599cce9e69f4ccb76"
  else
    expected_sha256="027473508ec25227972a8bc9182b15723f98cfa2e301746f8e2224c6a58517d5"
  fi

  if [ ! -f "$name/cmake/FindCEF.cmake" ]; then
    rm -rf "$name"
    if [ ! -f "$archive" ]; then
      echo "fetch-cef: downloading $archive (proprietary codecs: H.264/AAC)"
      curl -fL --retry 3 -o "$archive.part" "$url"
      mv "$archive.part" "$archive"
    fi
    echo "$expected_sha256  $archive" | sha256sum -c -
    echo "fetch-cef: unpacking $archive"
    stage="$(mktemp -d "$cache/.unpack.XXXXXX")"
    if ! unzip -q "$archive" -d "$stage"; then
      rm -rf "$stage"
      echo "fetch-cef: unpack failed" >&2
      exit 1
    fi
    if [ ! -d "$stage/$name/cmake" ]; then
      rm -rf "$stage"
      echo "fetch-cef: archive did not contain $name" >&2
      exit 1
    fi
    mv "$stage/$name" "$name"
    rm -rf "$stage"
  fi
else
  CEF_VERSION="${CEF_VERSION:-158.0.6+g23f1736+chromium-158.0.8127.89}"
  name="cef_binary_${CEF_VERSION}_${CEF_PLATFORM}_minimal"
  archive="$name.tar.bz2"
  url_name="${archive//+/%2B}"
  base="https://cef-builds.spotifycdn.com"

  if [ ! -f "$name/cmake/FindCEF.cmake" ]; then
    rm -rf "$name"
    if [ ! -f "$archive" ]; then
      echo "fetch-cef: downloading $archive (Spotify CDN)"
      curl -fL --retry 3 -o "$archive.part" "$base/$url_name"
      mv "$archive.part" "$archive"
    fi
    curl -fsSL -o "$archive.sha1" "$base/$url_name.sha1"
    echo "$(cat "$archive.sha1")  $archive" | sha1sum -c -
    echo "fetch-cef: unpacking $archive"
    stage="$(mktemp -d "$cache/.unpack.XXXXXX")"
    if ! tar xjf "$archive" -C "$stage"; then
      rm -rf "$stage"
      echo "fetch-cef: unpack failed" >&2
      exit 1
    fi
    if [ ! -d "$stage/$name/cmake" ]; then
      rm -rf "$stage"
      echo "fetch-cef: archive did not contain $name" >&2
      exit 1
    fi
    mv "$stage/$name" "$name"
    rm -rf "$stage"
  fi
fi

ln -sfn "$cache/$name" "$here/third_party/cef"
echo "fetch-cef: $here/third_party/cef -> $cache/$name"
