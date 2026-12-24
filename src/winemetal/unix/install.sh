#!/bin/sh

UNIX_INSTALL_DIR=$2
INSTALL_DIR="${DESTDIR%%/}${MESON_INSTALL_PREFIX}/${UNIX_INSTALL_DIR}"

mkdir -p "${INSTALL_DIR}"
cp "${MESON_BUILD_ROOT}/src/winemetal/unix/mullionmetal.so" "${INSTALL_DIR}/mullionmetal.so"


if [ $1 == "true" ]; then
    strip "${INSTALL_DIR}/mullionmetal.so" -x
fi
