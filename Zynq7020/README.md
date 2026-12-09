# Zynq-7020 UART to PWM (SystemVerilog)

This directory holds the sources of a standalone Vivado PL project. The STM32F407
sends PWM parameters over USART2, and the Zynq-7020 programmable logic handles UART
reception, frame parsing, CRC checking and PWM output without using the Zynq ARM PS.
The FPGA answers every frame with an ACK/NACK response frame, so the STM32 can tell
whether the parameters actually took effect.

## Current interface

- Serial: 115200 baud, 8 data bits, no parity, 1 stop bit (8N1), bidirectional
- Board: HelloFPGA Smart Zynq SP2, device `XC7Z020-CLG484`
- STM32 `PD5/USART2_TX` -> SP2 `J6/1` (FPGA U22, `uart_rx_i`)
- SP2 `J6/2` (FPGA T22, `uart_tx_o`) -> STM32 `PD6/USART2_RX`
- The two boards must share ground, and the IO level must be 3.3 V
- SP2 `J6/3` (FPGA W22, `pwm_out`) -> motor driver PWM input (never drive the motor directly)
- STM32 GND -> SP2 `J6/35` or `J6/36`
- On-board LED1 toggles once per valid configuration frame; LED2 stays lit after an
  error frame, and the next valid configuration frame clears it

J6 is on the HDMI side of the board and belongs to Bank 33. That bank's VADJ is
3.3 V by factory default, but check it with a multimeter before wiring. J6/39 and
J6/40 are 5 V: never connect them to the STM32 UART or to FPGA PL IO. When wiring
jumper cables, use the J6 pin 1 silkscreen or the square pad as the reference, not
the orientation of the board.

## Data frame

All multi-byte integers are little-endian. The CRC is CRC-16/CCITT-FALSE (initial
value `0xFFFF`, polynomial `0x1021`) and covers `version` through `flags`.

| Offset | Size | Field | SET_PWM value |
|---:|---:|---|---|
| 0 | 2 | Header | `AA 55` |
| 2 | 1 | version | `01` |
| 3 | 1 | command | `01` (SET_PWM) |
| 4 | 1 | payload length | `07` |
| 5 | 1 | sequence | Incremented by the STM32 for every frame |
| 6 | 4 | frequency_hz | 100 to 50000 Hz |
| 10 | 2 | duty_permille | 0 to 1000, i.e. 0.0% to 100.0% |
| 12 | 1 | flags | bit0 = PWM enable |
| 13 | 2 | CRC16 | Low byte first |

A new configuration takes effect only when the frame format, the CRC and the
parameter ranges all pass. An invalid frame never changes the current PWM.

## Response frame (FPGA -> STM32)

After every received frame, successful or not, the FPGA sends a 7-byte response so
the STM32 knows whether that frame took effect. The CRC algorithm is the same as for
the request frame and covers `version` through `sequence`.

| Offset | Size | Field | Description |
|---:|---:|---|---|
| 0 | 2 | Header | `AA 55` |
| 2 | 1 | version | `01` |
| 3 | 1 | status | `00` = OK, `01` = CRC error, `02` = frequency/duty out of range, `03` = frame format error |
| 4 | 1 | sequence | Echo of the request's sequence; `FF` on a frame format error, because the sequence was not read yet |
| 5 | 2 | CRC16 | Low byte first |

Only a UART physical-layer error (misaligned start/stop bit) produces no response:
at that point it is unknown which frame the bad byte belongs to, or whether it
belongs to any frame at all. That case shows up on LED2 only.

## Creating the Vivado project

The default part is already set to the Smart Zynq SP2's `xc7z020clg484-1`:

```bash
cd Zynq7020
vivado -mode batch -source create_project.tcl
# If the chip marking clearly shows speed grade -2:
# vivado -mode batch -source create_project.tcl -tclargs xc7z020clg484-2
```

`constraints/pins.xdc` binds the M19 clock, KEY1, the J6 header and the on-board
LEDs according to the official SP2 V1.3B schematic. The SP2 PL oscillator runs at
50 MHz, matching the top-level default `CLK_FREQ_HZ=50_000_000`, so nothing needs
to change.

To simulate in Vivado, the top-level testbench is `tb_zynq_uart_pwm`. It sends one
valid frame, checks the 20 kHz / 37.5% configuration and the matching ACK response,
then sends a frame with a bad CRC and confirms that the configuration is not
overwritten and that a NACK (status = CRC error) comes back.

## Standalone boot (running without a PC)

By default the bitstream can only be loaded over JTAG from a PC and is lost at power
off. To have the board run from power alone, the Zynq boot flow must go through the
PS to load the bitstream into the PL, even though this project does not use the
PS/ARM at all. That is why the `zynq_uart_pwm_top.sv` top level has an extra set of
`DDR_*`/`FIXED_IO_*` ports and an `INCLUDE_PS` parameter (default 1; the testbench
passes 0 to skip the PS7 simulation model, which is encrypted Xilinx IP that plain
xvlog cannot compile).

The board actually uses **SD card boot**, not QSPI flash: Vivado 2023.2 has a known
problem with QSPI-over-JTAG programming on 7-series Zynq and fails to program it.
SD card boot needs no JTAG at all: copy `BOOT.bin` to a FAT32 card and insert it.
The PS block design created by `create_ps_bd.tcl` still keeps the QSPI
configuration (in case it is needed later), but the current boot path uses SD0
(MIO 40..45).

For the full procedure (Vivado project and PS block design, bitstream synthesis,
Vitis platform/FSBL build and BOOT.bin packaging, SD card setup, boot mode DIP
switches, and the pitfalls hit along the way), see [`BOOT_SETUP.md`](BOOT_SETUP.md).

## RTL structure

- `rtl/crc16_pkg.sv`: CRC-16/CCITT-FALSE function, shared by request parsing and response transmission
- `rtl/uart_rx.sv`: UART RX with a two-flop input synchronizer and stop-bit check
- `rtl/uart_tx.sv`: UART TX, shifts out one bit at a time
- `rtl/pwm_packet_parser.sv`: frame sync, CRC16, range checks, atomic configuration
  update, and the status/sequence needed for ACK/NACK
- `rtl/response_frame_tx.sv`: assembles the 7-byte ACK/NACK response frame and sends it through `uart_tx`
- `rtl/serial_divider.sv`: bit-serial shift-and-subtract divider used by `pwm_nco`
  (a combinational divider would not meet timing at 50 MHz)
- `rtl/pwm_nco.sv`: 32-bit phase-accumulator PWM
- `rtl/zynq_uart_pwm_top.sv`: project top level
- `sim/tb_zynq_uart_pwm.sv`: self-checking SystemVerilog testbench

The PWM uses an NCO whose phase increment is computed from the frequency, so the
actual frequency has a very small quantization error; with a 50 MHz clock and this
project's 100 Hz to 50 kHz range, that is more than enough for motor PWM control.
