#!/bin/bash

set -euo pipefail

readonly version="1.4.313.0~rc2-1lunarg24.04-1"
readonly package="vulkan-validationlayers_${version}_amd64.deb"
readonly archive="${APT_CACHE_DIR:-${PWD}/apt-cache}/${package}"
readonly url="https://packages.lunarg.com/vulkan/pool/main/v/vulkan-validationlayers/${package}"
readonly hash="b100bfafac3df98c5d8ef5a572b423bcd9ebf3fab963e2e68957f4bf6f2423f0"

mkdir -p "$(dirname "${archive}")"
if ! echo "${hash}  ${archive}" | sha256sum -c -; then
    curl -fL --retry 3 "${url}" -o "${archive}.new"
    echo "${hash}  ${archive}.new" | sha256sum -c -
    mv "${archive}.new" "${archive}"
fi

dpkg -i "${archive}"
