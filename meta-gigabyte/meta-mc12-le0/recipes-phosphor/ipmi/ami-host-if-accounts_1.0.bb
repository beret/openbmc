SUMMARY = "AMI host-interface credential provider for the MC12-LE0"
DESCRIPTION = "Answers AMI NetFn 0x32 host-interface status and credential \
requests using BIOS-only salted verifiers held in a lifetime-locked RAM store. \
Automatic BIOS access follows the persistent administrator Enabled policy. \
Startup removes only verified local/Internal legacy bootstrap accounts and \
fails closed if cleanup or policy lookup fails."

# Agent/generator: Oh My Pi harness, model openrouter/openai/gpt-6.1-sol.

LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/Apache-2.0;md5=89aea4e17d99a7cacdbeed46a0096b10"

DEPENDS = "phosphor-ipmi-host phosphor-logging sdbusplus mc12-host-interface openssl nlohmann-json boost"
RDEPENDS:${PN} = "phosphor-user-manager"

FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}/files:"

SRC_URI = " \
    file://main.cpp;subdir=ami-host-if-accounts \
    file://meson.build;subdir=ami-host-if-accounts \
    file://mc12-host-interface.conf \
    "

S = "${UNPACKDIR}/ami-host-if-accounts"

inherit meson pkgconfig

do_install:append() {
    install -d ${D}${datadir}/dbus-1/system.d
    install -m 0644 ${UNPACKDIR}/mc12-host-interface.conf ${D}${datadir}/dbus-1/system.d/
}

# ipmid dlopens every regular .so in this directory.
FILES:${PN} += "${libdir}/ipmid-providers ${datadir}/dbus-1/system.d"
