# Team 4 PCB firmware

We based the PCB firmware on the team's [Lab 5 firmware at `5ac0b90`](https://github.com/fmarples/18649_team4/tree/5ac0b9012e80aababa6f1436d51fc87b52b7c639/lab5) with separate PCB pin and timer mappings. Steering uses the Lab 5 calibration and fault behavior. The rear maps the Lab 5 brake and throttle commands to both motor bridges. A separate check enables propulsion only while the front reports a fresh, valid battery reading and the operator has armed the drive.

| Target | Programming header | Physical outputs | Startup indication |
| --- | --- | --- | --- |
| Front steering, U50 / N2 | J501 | PA9, TIM1 channel 2, drives the servo signal at J90 pin 3. PA3 measures the battery. | D510 flashes twice per group |
| Rear drivetrain, U60 / N3 | J601 | PA9 and PB7 drive L298 enables A and B at 10 kHz. PB13, PB14, PB15 and PC10 drive IN1 through IN4. | D610 flashes three times per group |

The status LED identifies the running image even if CAN initialization fails. Both targets use the internal 16 MHz oscillator and PLL to generate an 84 MHz system clock. The console runs on USART6 at 115200 baud, 8N1. Use J502 on the front or J602 on the rear. Pin 1 is the target TX and pin 3 is ground. The two physical CAN buses use the fabricated board order in both zones. The rear leaves PB4 available as an encoder input. The PCB has no header for the Lab 5 PPS output. See the [fabricated pin map](https://github.com/fmarples/18649_team4/blob/fae4e49d95890cd4f427d9a69ed188078044cf7f/lab4/Pin-map.csv).

## Build

Use the Zephyr 4.3.0 workspace and SDK 0.17.4 described in the Lab 5 README. In these commands, replace `<repo>` with the path to this checkout. The explicit overlay selects the PCB wiring. Each zone has its own build directory and role configuration.

```sh
west build -b nucleo_f401re -d <repo>/build/pcb-front <repo>/lab5/stm32_zephyr -- -DDTC_OVERLAY_FILE=boards/team4_front.overlay -DEXTRA_CONF_FILE=prj_n2.conf
west build -b nucleo_f401re -d <repo>/build/pcb-rear <repo>/lab5/stm32_zephyr -- -DDTC_OVERLAY_FILE=boards/team4_rear.overlay -DEXTRA_CONF_FILE=prj_n3.conf
```

For programming, select `zephyr/zephyr.hex` in the matching build directory. Use J501 and J601 separately, verify the written image, then check the status LED or USART6 console. The application starts at `0x08000000`. It reserves `0x08040000` through `0x0807FFFF` for Raft storage, so use sector programming and verification.

## Steering and propulsion

Front steering starts with the servo signal low. After the first valid control command, the steering task sends one pulse every 20 ms. The calibrated pulse widths are 1.2 ms left, 1.6 ms center and 2.0 ms right. A local zone failure holds the last position. Steering works independently of motor arming.

The Lab 5 Nucleo rear image exposes one motor PWM test point and a direction marker. The PCB instead needs two enables and four direction inputs. With drive armed, positive throttle commands the same duty on both bridges. The two wheel polarities follow the team's Lab 2 harness. Zero throttle coasts. An error or a nonzero brake command selects full dynamic braking while battery permission is valid. When permission expires, both enables go low, including during a brake command. The Lab 5 encoder/PID timing workload is unchanged. Motor speed is commanded by throttle duty.

For the assembled board, PA3 samples the protected pack rail through the 100 kΩ / 10 kΩ divider at 100 Hz. The front uses the MCU's factory-calibrated internal reference to convert the ADC reading to millivolts. With a healthy cockpit, both pedal values at zero, and at least 11.1 V, tap the red **B** button on the team's Logitech G920 to arm. The wheel proxy calls it **Button 1**. The A button is the Lab 5 self-test. The front latches a fault at or below 10.5 V, above 12.9 V, or on an invalid or stale measurement. Correct the cause before cycling power. The `battery_status` shell command on J502 reports the measured pack voltage, supply voltage, sample count, permit and fault state. [Team battery design and thresholds](https://github.com/fmarples/18649_team4/blob/fae4e49d95890cd4f427d9a69ed188078044cf7f/lab4/Battery-LiPo.md)

The PCB-specific status frame uses CAN ID `0x350`. Bytes 0–3 contain the global sample timestamp in milliseconds and bytes 4–5 carry the Raft term, both little-endian. Byte 6 is zero for an inhibited drive or the permitted voltage in 10 mV steps above 10.5 V. Byte 7 is the catalog CRC. Rear checks the timestamp, term and clock state before enabling either bridge. Duplicate frames cannot extend the 100 ms freshness window. Normal operation on intact CAN buses works with the existing Pi software. If the Pi is the only bridge between front and rear during a two-cut test, it needs the updated shared library to forward this additional ID.

## Pi GPIO on the fabricated board

Select the `pcb` GPIO profile when the Pi is plugged into J70. J70 pin 36
(BCM16) connects to SW70, which grounds the line when pressed. The PCB
profile reads SW70 as an active-low input with its board pull-up. The original
bench profile drives that same pin as PPS. Verify the running profile before
pressing SW70. The other Pi markers, LEDs and clock signals keep their
original assignments. The PCB profile has no electrical Pi PPS output.

For a manual cockpit launch, add `--gpio-profile pcb` to the usual command.
For the installed boot service, use `sudo systemctl edit team4-lab5-cockpit.service`
on the Pi and add these two lines in the editable override area:

```ini
[Service]
Environment=LAB5_GPIO_PROFILE=pcb
```

Save the override, restart the service with the car stationary, and read a
fresh status line:

```sh
sudo systemctl restart team4-lab5-cockpit.service
timeout 6s tail -n 0 -F "$HOME/.local/state/team4-lab5/service.log" | grep -m1 -o '"gpio_profile": "[^"]*"'
```

Look for `"gpio_profile": "pcb"`. Restarting briefly interrupts N1. A single
press of SW70 latches the same cockpit fault as wheel button A. Release it
and press again within 500 ms to clear. Holding it counts once, and a button
held during startup must be released before the first press. On a separate
Nucleo bench, select `bench` to restore Pi PPS on BCM16.

## December 9 hardware check

We programmed and verified the front commissioning image on U50 through J501. After software reset, two SWD reads showed the scheduler tick increasing, the PLL running from the internal oscillator, both local CAN controllers initialized, and the steering output low with a zero timer compare value. The servo and motor loads were disconnected. At this stage we had only checked startup.

We then read a different chip ID through J601, backed up U60, and programmed the rear image. Flash read-back passed. After reset, two SWD reads showed the scheduler advancing and both rear CAN controllers initialized. The MCU read both motor enables and all four direction pins low, with zero compare values on both PWM timers.

With the wheel connected, CAN traffic and both blinkers worked, but the servo signal at J90 pin 3 stayed low with the commissioning firmware. We flashed U50 with the original Lab 5 steering task on PA9. The MCU reported a 20 ms timer period and a 1.590 ms high pulse at the sampled wheel position. We then verified that the steering moved in both directions. This hardware check used the steering-only front image. The prepared front image adds the pack monitor to this steering task.

We then programmed and verified the motor-driving rear image on U60 through J601. Only application sectors 0 through 4 were erased. After reset the scheduler advanced, CAN initialization completed, and two live reads showed zero duty on both motor enables and all four direction pins low. The steering-only front image was still installed, so the rear had no battery permit. This verifies inhibited startup.

We then flashed the matching front firmware from `dbd833a` through J501. Flash readback passed. Only application sectors 0 through 4 were erased. After reset, the sample counter advanced from 1557 to 1819. The ADC reported pack voltages of 11.883, 11.844 and 11.871 V, with an estimated MCU analog supply of 3.285 to 3.293 V. Both pedals read zero, drive stayed disarmed, and the front reported no battery fault. The steering timer commanded a 1.607 ms pulse every 20 ms. A subsequent multimeter reading at J41 was 11.82 V, 24 to 63 mV below the three earlier ADC readings. The readings agreed within 0.6% at this operating voltage.

The Pi then captured two battery-status frames (CAN ID `0x350`) on `can0` and two on `can1`, sampling each interface in turn. The four frame checksums passed. Their embedded sample timestamps advanced from 213692 to 213722 ms in 10 ms steps. All four reported term 64 and a zero drive-permission byte. This confirms that the disarmed status reached the Pi on both buses.

With both drive wheels raised and the matched [PCB firmware at `dbd833a`](https://github.com/fmarples/18649_team4/commit/dbd833a8a5770e2763f265b32fb9eec9f583059a) installed, we armed the drive from the wheel. Both drive wheels turned in the car's forward direction and stopped when we released the accelerator. The front recorded up to 88% accelerator input, then a separate 33% brake input, and finished with both pedals at zero. Across 172 samples, all three nodes and six links were present, the cockpit was healthy, and the front reported no battery fault. This test verified unloaded forward motion and stopping on release. We have not measured active braking or the low-voltage cutoff on the assembled PCB.
