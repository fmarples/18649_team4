# Team 4 PCB firmware

The PCB configurations reuse the Lab 5 network application and target the two STM32F401REs on Team 4's fabricated controller. During initial commissioning, both images keep their physical actuator outputs inactive even when they receive a drive command.

| Target | Programming header | Physical outputs | Startup indication |
| --- | --- | --- | --- |
| Front steering, U50 / N2 | J501 | TIM1 channel 2 on PA9, zero servo pulse by default | D510 flashes twice per group |
| Rear drivetrain, U60 / N3 | J601 | TIM1 channel 2 on PA9 and TIM4 channel 2 on PB7 keep both L298 enables low. PB13, PB14, PB15 and PC10 hold its direction inputs low. | D610 flashes three times per group |

The status LED identifies the running image even if CAN initialization fails. Both targets use the internal 16 MHz oscillator and PLL to generate an 84 MHz system clock. The console runs on USART6 at 115200 baud, 8N1. Use J502 on the front or J602 on the rear. Pin 1 is the target TX and pin 3 is ground. The two physical CAN buses use the fabricated board order in both zones. The rear leaves PB4 available as an encoder input. The PCB has no header for the Lab 5 PPS output. See the [fabricated pin map](https://github.com/fmarples/18649_team4/blob/fae4e49d95890cd4f427d9a69ed188078044cf7f/lab4/Pin-map.csv).

## Build

Use the Zephyr 4.3.0 workspace and SDK 0.17.4 described in the Lab 5 README. In these commands, replace `<repo>` with the path to this checkout. The explicit overlay selects the PCB wiring. Each zone has its own build directory and role configuration.

```sh
west build -b nucleo_f401re -d <repo>/build/pcb-front <repo>/lab5/stm32_zephyr -- -DDTC_OVERLAY_FILE=boards/team4_front.overlay -DEXTRA_CONF_FILE=prj_n2.conf
west build -b nucleo_f401re -d <repo>/build/pcb-rear <repo>/lab5/stm32_zephyr -- -DDTC_OVERLAY_FILE=boards/team4_rear.overlay -DEXTRA_CONF_FILE=prj_n3.conf
```

For initial programming, select `zephyr/zephyr.hex` in the matching build directory. Use J501 and J601 separately, verify the written image, then check the status LED or USART6 console. The application starts at `0x08000000`. It reserves `0x08040000` through `0x0807FFFF` for Raft storage, so use sector programming and verification.

## Actuator bring-up

The first front image keeps PA9 inactive. A separate front build can enable steering by adding `-DCONFIG_LAB6_PCB_STEERING=y` to the front CMake arguments in a separate build directory. With this option, the servo receives pulses only while the node has a valid, fresh control command and healthy system state. Verify the pulse on the unloaded servo connector before connecting the servo.

The rear commissioning image keeps the H-bridge disabled. Closed-loop wheel control requires encoder feedback, motor polarity checks, and a fresh battery permit from the front node. The board design documents the outstanding [battery protection integration](https://github.com/fmarples/18649_team4/blob/fae4e49d95890cd4f427d9a69ed188078044cf7f/lab4/firmware/README.md).

## December 9 hardware check

We programmed and verified the front commissioning image on U50 through J501. After software reset, two SWD reads showed the scheduler tick increasing, the PLL running from the internal oscillator, both local CAN controllers initialized, and the steering output low with a zero timer compare value. The servo and motor loads were disconnected. Bus traffic and actuator response require separate tests.

We then read a different chip ID through J601, backed up U60, and programmed the rear image. Flash read-back passed. After reset, two SWD reads showed the scheduler advancing and both rear CAN controllers initialized. The MCU read both motor enables and all four direction pins low, with zero compare values on both PWM timers.
