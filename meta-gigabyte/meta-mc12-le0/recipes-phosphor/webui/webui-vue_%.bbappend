FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"

SRC_URI:append:df-mc12-le0-bringup = " file://0001-policies-add-automatic-bios-access-toggle.patch"
