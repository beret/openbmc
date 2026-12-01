# Use phosphor-logging over D-Bus for Redfish EventLog; the legacy
# /var/log/redfish backend is not populated on this image.
PACKAGECONFIG:append = " redfish-dbus-log"

FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"
SRC_URI:append:df-mc12-le0-bringup = " file://0001-mc12-ram-host-interface-auth.patch"
DEPENDS:append:df-mc12-le0-bringup = " mc12-host-interface openssl nlohmann-json"
RDEPENDS:${PN}:append:df-mc12-le0-bringup = " mc12-host-interface-firewall"
EXTRA_OEMESON:append:df-mc12-le0-bringup = " -Dmc12-host-interface=enabled"

EXTRA_OEMESON:append = " \
    -Dhttp-body-limit=65 \
"
