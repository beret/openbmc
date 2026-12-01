FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"

SRC_URI:append = " file://sol_settings.override.yml"
SRC_URI:append:df-mc12-le0-bringup = " file://automatic_bios_access.override.yml"
