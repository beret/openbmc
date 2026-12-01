SUMMARY = "Enforce the MC12 internal BIOS interface ingress boundary"
LICENSE = "Apache-2.0"
LIC_FILES_CHKSUM = "file://${COMMON_LICENSE_DIR}/Apache-2.0;md5=89aea4e17d99a7cacdbeed46a0096b10"
FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}/files:"
SRC_URI = "file://firewall.nft file://mc12-host-interface-firewall.service file://bmcweb-firewall.conf"
S = "${UNPACKDIR}"
inherit allarch systemd
RDEPENDS:${PN} = "nftables"
SYSTEMD_SERVICE:${PN} = "mc12-host-interface-firewall.service"
SYSTEMD_AUTO_ENABLE:${PN} = "disable"
do_install() {
    install -d ${D}${datadir}/mc12-host-interface ${D}${systemd_system_unitdir}/bmcweb.service.d
    install -m 0644 ${UNPACKDIR}/firewall.nft ${D}${datadir}/mc12-host-interface/firewall.nft
    install -m 0644 ${UNPACKDIR}/mc12-host-interface-firewall.service ${D}${systemd_system_unitdir}/
    install -m 0644 ${UNPACKDIR}/bmcweb-firewall.conf ${D}${systemd_system_unitdir}/bmcweb.service.d/20-mc12-host-interface.conf
}
FILES:${PN} += "${datadir}/mc12-host-interface ${systemd_system_unitdir}/bmcweb.service.d"
