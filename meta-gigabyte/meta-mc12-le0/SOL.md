# Serial over LAN (SOL)

The host COM1 is the BMC's **UART1 LPC SUART**, exposed to the host as the
legacy `0x3f8/IRQ4` port. The BMC side is UART4:

```
uart4:uart1 uart1:uart4
```

This matches the stock `solagent` route. No physical COM1 cable is required.
The BMC VUART and the physical COM1/IO1 header are not used for this path.

## BIOS settings

- **SuperIO COM1**: enabled. If the setup screen says "reset required", apply
  it with a **full AC power cycle**, not a warm reboot.
- **Console Redirection**: enabled, port **COM1**, **115200 8N1**, flow control
  **none**. This covers POST/BIOS output; TrueNAS supplies its own
  `console=ttyS0,115200` for the OS.
- Both settings must select the same COM1.

After the power cycle the host must report a real UART:

```
# cat /proc/tty/driver/serial
0: uart:16550A port:000003F8 irq:4
```

`uart:unknown` and `EIO` on `/dev/ttyS0` mean the BMC UART1 is still not
visible to the host (BIOS SuperIO setting not applied, or BMC UART1 held in
reset).

## BMC side

- obmc-console: `/etc/obmc-console/server.ttyS3.conf`, UART4 at 115200,
  `console-id = default`.
- BMC UART1 must be enabled in the device tree (`&uart1 { status = "okay"; }`)
  so the kernel enables its clock and deasserts its LPC reset.
- Routing should show UART1 selected for UART4:

```
# cat /sys/bus/platform/drivers/aspeed-uart-routing/1e78909c.uart-routing/uart4
io4 io1 io2 io3 [uart1] uart2 uart3 io6
```

- IPMI SOL is enabled for both RMCP+ channels (`eth0` and `eth1`).
- IPMI LAN: `ipmitool -I lanplus -H <bmc> -U <user> -P <password> sol activate`
- Shell console: `ssh -p 2200 <user>@<bmc>`
