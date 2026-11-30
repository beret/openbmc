SUMMARY = "AMI host-interface credential provider for the MC12-LE0"
DESCRIPTION = "Answers AMI NetFn 0x32 host-interface status and credential \
requests with dedicated priv-operator/redfish accounts. HostAutoOS is disabled \
unless MC12_HOST_IF_OS=1. bmcweb still needs a host-interface-only \
authentication or usb0 network restriction before these credentials are \
isolated from LAN authentication."

LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/Apache-2.0;md5=89aea4e17d99a7cacdbeed46a0096b10"

DEPENDS = "phosphor-ipmi-host phosphor-logging sdbusplus"
RDEPENDS:${PN} = "phosphor-user-manager shadow"

FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}/files:"

SRC_URI = " \
    file://main.cpp;subdir=ami-host-if-accounts \
    file://meson.build;subdir=ami-host-if-accounts \
    "

S = "${UNPACKDIR}/ami-host-if-accounts"

inherit meson pkgconfig

# ipmid dlopens every regular .so in this directory.
FILES:${PN} += "${libdir}/ipmid-providers"
