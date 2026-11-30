# The MC12-LE0 has two BMC NICs. channel_config.json maps RMCP+ channel 1
# to eth1 and channel 2 to eth0, but the base recipe only enables the
# default eth0 instance. Enable the eth1 instance too so IPMI and SOL work
# on both BMC addresses.
SYSTEMD_SERVICE:${PN} += " \
    phosphor-ipmi-net@eth1.service \
    phosphor-ipmi-net@eth1.socket \
    "
