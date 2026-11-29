FILESEXTRAPATHS:prepend := "${THISDIR}/${PN}:"

# Bring-up reply capture: records the exact KCS request/response frames in
# /tmp/ami-kcs-reply.log. The patch builds only with MC12_KCS_TRACE=1 (kept
# out of the default image); at runtime it stays inert unless MC12_KCS_DIAG
# is set on the service.
MC12_KCS_TRACE ?= "0"
SRC_URI:append = "${@' file://0001-kcsbridge-record-kcs-replies.patch' if d.getVar('MC12_KCS_TRACE') == '1' else ''}"
