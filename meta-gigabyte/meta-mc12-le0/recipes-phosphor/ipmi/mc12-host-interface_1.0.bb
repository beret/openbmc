SUMMARY = "Volatile MC12 host-interface authentication state helpers"
DESCRIPTION = "Shared RAM-only bootstrap verifier and firmware transfer lifecycle contract."
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/Apache-2.0;md5=89aea4e17d99a7cacdbeed46a0096b10"

FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}/files:"
SRC_URI = "file://host_interface.hpp"
S = "${UNPACKDIR}"

inherit allarch

ALLOW_EMPTY:${PN} = "1"

# Header-only: crypto and JSON dependencies belong to the consuming recipe.
do_install() {
    install -d ${D}${includedir}/mc12
    install -m 0644 ${UNPACKDIR}/host_interface.hpp ${D}${includedir}/mc12/host_interface.hpp
}
