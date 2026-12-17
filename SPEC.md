# Bitling — An Embedded Engineering Game

**Product and engineering specification · v0.4**

**Agreed direction:** “B，原理+工程实践” — real principles and engineering practice, original silicon.

## 1. What the player learns to do

Bitling is a game about learning embedded engineering by building things in a persistent 3D electronics lab. A player who has never programmed a microcontroller should be able to complete a first project entirely inside the game, explain why it works, and use that knowledge to make something different.

The player starts with a development computer, a development board and a small kit. They learn to use the board, then to understand its design, then to build a system around a bare chip. Their instruments, toys, computers and radios can stay on the desk and become parts of later projects. **The Living Desk is the player's accumulated work, not the starting inventory.**

Three decisions govern the design:

- **Transfer the skill.** Reading a pinout, identifying ground, selecting a target, interpreting a compiler error and tracing a signal should be useful at a physical bench. Bitling parts have their own names, limits, registers and SDK. A player moving to another vendor will need that vendor's documentation and tools.
- **Keep cause and effect intact.** The LED lights because the running firmware drives a pin and current flows through a circuit. A lesson, UI button or Agent cannot award the effect independently of those conditions.
- **Let the player own the experiment.** Examples are editable projects. A valid alternative circuit or program works without following a prescribed sequence. Guidance and external help are optional. The result remains usable when the lesson ends.

## 2. The first session: give the board a heartbeat

The first invitation is concrete: **“让这块板子每秒闪一次。然后，让它按你喜欢的节奏闪。”** The player sees an unpowered board, a data cable and an awake computer. No firmware has to be built on the player's real computer first.

1. **Find the light.** Turn the board over, read the silkscreen and open its illustrated quick start on the computer. Locate the power indicator and the programmable LED. The schematic shows which one the MCU can control.
2. **Connect.** Plug the board into the computer. Power appears. The computer reports a new device. The power indicator alone is not evidence that a program was uploaded.
3. **Read and predict.** Open the starter C project. Find the GPIO configuration, the output change and the wait between changes. The guide explains enough C to change one value and predicts what a full on/off cycle means.
4. **Build and flash.** Build the project, identify the connected board, program it and observe the reset. Watch the actual board while the computer is still visible. The LED changes state every 500 ms: one full cycle per second.
5. **Make the distinction visible.** Change the interval to 100 ms and save. The board does not change. Build; it still does not change. Flash; it now completes five cycles per second. Disconnect power and reconnect it: the new program starts again without the editor.
6. **Make it yours.** Produce a double pulse followed by a long pause, or choose another recognizable pattern. Keep the project and the programmed board. No prescribed source text is required.

The first independent challenge is to move the heartbeat to an external LED on another GPIO. The player has the pinout, breadboard diagram, LED data, resistors and a meter. They must connect a return path and change the program. A worked solution is available on request, but the challenge never silently rewires the board.

The important moment is when a player sees a dark LED, measures the **right voltage on the wrong pin**, and knows whether to move a wire or edit the program.

## 3. Learning through projects

### 3.1 The recurring loop

**Choose something to make → consult a reference → predict → wire and program → run → measure → revise → keep the result.** A player can enter at any point, including taking apart a working example or investigating a broken one.

Each guided project gives the player a reason to build, a small set of relevant parts and documents, a visible or measurable result, a likely mistake to investigate and a way to adapt the design. The guide introduces terms when the player needs them and explains a line of C in terms of what it changes on the desk.

Hints progress from a question to a place to look, then a measurement, then a worked explanation. For a dark external LED: “电源灯亮了吗？” → “程序里配置的是哪个 GPIO？在排针图上找找它。” → “先让输出保持高电平。黑表笔接 GND，红表笔分别测程序指定的引脚和跳线接的引脚。” The player can decline help, repeat a measurement or return to free building.

### 3.2 A path from user to designer

These are connected project ideas, not mandatory unlocks. A player may start with a reference project, skip ahead or build something the game never anticipated.

| What the player wants | Engineering practice | What they can try next |
| --- | --- | --- |
| Give a board a heartbeat | Source, build, flash, reset, GPIO direction and timing | Change the rhythm and predict what survives power loss |
| Light an external indicator | Pin numbering, breadboard buses, polarity, current limiting, common ground | Move it to a different pin and diagnose an open circuit |
| Make a reliable button | Inputs, pull resistors, active-low logic, sampling and debounce | Explain an idle reading and count one action per press |
| Make a lamp breathe | Clock source, timer, PWM frequency and duty cycle | Watch the pulses widen on a scope as the lamp brightens at a fixed frequency |
| Find out what the board is thinking | UART, framing, baud rate, serial logs and breakpoints | Recover a silent link by following TX from code to receiver |
| Put a reading on a screen | Voltage divider, ADC reference, SPI or I²C, device initialization | Distinguish a bad reading from a failed display transaction |
| Build a pocket pet or instrument | Events, interrupts, memory, storage, audio, power and enclosure fit | Keep controls responsive while updating a screen or generating sound |
| Replace the development board | Read a schematic, select a package, supply power, clock, reset and programming access | Flash and boot a player-built minimum system independently |
| Make two creations cooperate | Protocols, buffering, timing, error handling, optional RF | Reuse one device as a tool or service for another |

The first projects assume no embedded experience. Advanced projects can introduce DMA, privileged execution, virtual memory and a homebrew OS when the selected silicon supports them. Each project explains how the hardware behaves, how it can fail and which instrument can reveal the difference.

### 3.3 Documentation is equipment

Provide an offline, searchable library on the development computer. Start with an annotated board photo or render and quick start. Link progressively to the board schematic, connector map, bill of materials, chip datasheet, register reference, SDK headers, tool help and editable examples.

The documents answer different questions. A **datasheet** gives package drawings, pin functions, supply and operating limits. A **reference manual** gives register addresses, reset values, access rules, clocking and peripheral sequences. A **board schematic** explains what was actually wired, including onboard loads, jumpers and the programmer. A **project guide** explains why a particular design works. The player can follow a label from any of these to the corresponding physical object and back.

Chinese text, input, filenames, comments and diagnostics context must work throughout the player workflow. Preserve identifiers, commands and original compiler diagnostics; explanations may translate them without changing their meaning. Explain abbreviations on first use. Reading a reference must not require a browser outside the game.

## 4. Four things the game must keep distinct

| Object | What it owns | What it is not |
| --- | --- | --- |
| **Development computer** | The player's files, editor, terminal, toolchain, manuals and connections to instruments and targets | The real host desktop, a serial display, or an advanced board the player must first build |
| **Chip / MCU** | A packaged part with physical pins, a documented electrical interface, CPU, memory, peripherals and nonvolatile firmware | A PCB with invisible power, a USB port and an automatically attached programmer |
| **Board** | A substrate, components, copper and connectors. A development board is a particular reusable assembly around a chip | The identity of the CPU, or a guarantee that any CPU is present |
| **Device** | A useful assembly of boards, controls, wiring, firmware, power source and optional case | A special UI widget that imitates the finished product |

A breadboard or passive adapter can exist without a CPU. A USB-to-serial bridge can enumerate even if the target MCU is held in reset. Changing a project's selected target does not move a cable. A powered display can be blank. The simulation and the interface must be able to express these distinctions.

## 5. The physical lab

### 5.1 True relative scale

**“真实比例” is a mechanical requirement.** Board outline and thickness, hole diameter and pitch, component body and lead dimensions, package height, connectors, cable ends, tools and enclosure clearances share one physical scale. Physical transforms use metres; mechanical drawings and measurements use millimetres. Any renderer scale conversion applies uniformly to the whole lab.

Each buildable part has nominal dimensions and mating geometry. Real parts follow manufacturer mechanical drawings or package standards. Original Bitling parts have dimensioned drawings and plausible packages.

- A 2.54 mm header spans 22.86 mm between the first and tenth pin centres. Its pins line up with ten compatible holes without stretching the mesh. Board edges extend beyond the outer hole centres.
- An imperial 0805 resistor has a nominal 2.0 × 1.25 mm body. Its pads and body are different things. It does not plug into a breadboard like an axial resistor.
- Package orientation, pin 1, polarity marks, connector keys, contact side and mounting heights remain legible at working distance. A chip package, breakout module and development board are separate assets.
- Snapping follows the actual footprint, not a universal 2.54 mm grid. Only compatible leads and connectors mate. Reject impossible fits with a geometric explanation; allow physically possible electrical mistakes.

Zoom, a magnifier, focus views, larger hit regions and optional labels make tiny parts usable without changing dimensions, contact positions or connectivity. A measurement view lets players measure distances directly.

### 5.2 Physical detail and electrical identity

At desk scale the player can distinguish boards, connectors and controls. Up close, the solder mask, silkscreen, exposed pads, traces, formed leads and connector contacts show how parts fit and where a probe can reach. Visible routing and markings on both faces agree with the schematic and pinout.

Mesh anchors (`pin_*`, `display_*`, `led_*`, `ctrl_*`, `probe_tip`, `board_mount`, `cutout_*`) coincide with the physical features they represent. Each pin anchor maps to a specific package pin and electrical terminal regardless of placement, rotation or viewing side. For example, `pin_0` is a mesh identifier, not a datasheet pin number. Working contacts determine electrical connections.

### 5.3 Building and using hardware

The starter kit includes a development board, compatible USB data cable, solderless breadboard, jumpers, LEDs, resistors, a pushbutton and a multimeter. Further projects add potentiometers, capacitors, diodes, regulators, headers, displays, sensors, logic parts, audio parts, RF modules, perfboard, soldering tools, programmers and instruments. Parts can be replaced without restarting a project.

- **Browse and handle:** orbit, pan, zoom, pick up, rotate, inspect both faces, plug and unplug leads, press buttons and turn knobs. A focused view can keep a terminal or schematic beside the physical target. Typing into the computer never fires bench shortcuts.
- **Prototype:** breadboard spring contacts and rail breaks follow the actual breadboard diagram. An inserted lead connects to its contact group without solder. Two nearby but isolated groups remain isolated.
- **Assemble:** on perfboard, placement, solder joints, copper links and insulated wires have distinct meanings. Flip the board to work underneath without mirroring pin identities. Clean soldering and desoldering are deliberate actions. No random cold joints, accidental bridges or dexterity penalties. Deliberately connecting two pads still changes the circuit.
- **Finish:** mount an assembly in a compatible enclosure. Closed, translucent and bare-board views preserve state and wiring. Ports, displays and physical controls align with their openings. LEDs and screens reflect live electrical or framebuffer state. Buzzers and speakers sound from their positions on the desk, with direct monitoring available.

## 6. The in-game Linux development computer

### 6.1 A working environment, not a screenshot

The computer is present from the first session. Its monitor is usable in the 3D scene and in a readable focused view of the same session. The player can edit code, consult a pinout, build, flash, monitor serial output and debug without switching to their real desktop. Switching views preserves open files, terminal state and running hardware.

Provide a coherent Linux-style subset: persistent home and project directories, paths and a working directory, an editor with save and error navigation, terminal history, file inspection, build output, connected devices, serial monitor and debugger. A real Linux kernel, full distribution, general package manager and arbitrary shell compatibility are unnecessary. Unsupported commands fail honestly. The terminal and graphical controls operate on the same files, devices and tools.

Example terminal session:

```console
$ cd ~/projects/heartbeat
$ ls
main.c  Makefile
$ ls /dev/ttyACM*
/dev/ttyACM0
$ make
$ make flash
```

File listings, device names and command results reflect the current session. In-game help describes the supported commands, project formats and targets, including which files control the build.

### 6.2 Source, binary and running program

Keep **unsaved edits**, **saved source**, **build output**, **programmed flash** and **running volatile state** distinct. Make it easy to see which project, build and physical target are involved.

1. Save the project in the game workspace. Build the saved source with a real cross-compiler and linker. Provide a working starter project, startup code and SDK; let the player inspect them.
2. Present real diagnostics with source locations. Distinguish compilation, linking and programming failures. A failed build cannot silently fall back to flashing an old image. Explicitly choosing an earlier successful artifact is a different action.
3. Identify a reachable target and a compatible programming path. If two identical boards are connected, let the player distinguish them physically and by identity. Never guess from a transient port name alone.
4. Program the selected chip, report success or failure and show the actual reset/run behavior of that board. A disconnected or incompatible target cannot report success. A preflight failure leaves the old program intact.
5. Reset or power-cycle the board. Firmware remains, startup initializes volatile state, and the program can run without the programming connection if another valid supply is present. Saving source, closing the IDE or disconnecting data alone does not erase flash.

The first project uses a rhythm slow enough to see. Players can trace the conversion from timer ticks to milliseconds and see why two equal toggle intervals make one full period.

### 6.3 The cable matters

The starter board design must document its power input, regulation, clock, reset, boot behavior, programmable LED, accessible GPIO, ground, serial path and programming/debug interface. They may be integrated or discrete. Show what the USB connector actually reaches. Model the observable effects of connection, power, enumeration and programming; USB packet-level simulation is unnecessary.

A serial port is not automatically a programmer. If the board uses an onboard probe exposing both functions, explain their separate roles. If it uses a serial bootloader, entering that boot mode matters. A power-only connection may light the power LED without exposing data. Removing a cable removes the corresponding computer endpoints. Existing open tools report disconnect rather than reading a different board that later gets the same port name.

Serial output originates in the target's UART and traverses the documented link. Debugging uses a reachable debug interface: halt, inspect, step, set a breakpoint and resume. Halting one target leaves other powered boards running. A bare-chip system needs a programming path of its own, such as an external programmer.

## 7. Electrical behavior and diagnosis

### 7.1 What must be credible

The electrical model includes supplies, return paths, net connectivity, drive modes, pulls, thresholds, polarity, current limits and fault states. A closed circuit requires an actual return path, not an implicit global ground. An MCU without its required supply or held in reset does not execute firmware.

| Situation | What the player can observe and investigate |
| --- | --- |
| Correct external LED circuit | With a 3.3 V high, a 2.0 V red LED model and 220 Ω in series, the resistor drops 1.3 V. By `I = V / R`, current is approximately 5.9 mA. A low output turns it off. |
| Open return or reversed LED at a safe reverse voltage | No forward current. The output can still switch. The player can trace the circuit with the meter. |
| Missing current limiter | Excess current can damage the LED. Explain the modeled limit, leave a failed part open until replaced, and let the player correct the design. |
| Conflicting outputs or supply short | Report a net fault and apply documented protection. Removing the short and restoring power must have a defined recovery path. |
| Floating button input | An undriven input is not a reliable zero. A pull changes the idle state; pressing the button establishes the opposite state in the example circuit. |
| Silent serial link | Check power, reference, TX/RX routing, baud and firmware activity. A scope may see valid TX transitions while the serial monitor receives nothing. |
| Miswired display bus | Firmware can run and issue transactions while the display stays blank. Probe the relevant signals or inspect decoded traffic. |

Damage and protection are simplified teaching models. The documentation explains the limits of each part, including its current rating and input voltage tolerance, and distinguishes modeled fault behavior from predictions about physical hardware.

### 7.2 Instruments and optional teaching aids

- **Multimeter:** measure voltage between two probes, not an unexplained global reference. Check continuity on an unpowered circuit. When teaching current measurement, put the meter in series and explain the hazard of placing a low-resistance current range across a supply.
- **Oscilloscope:** attach a reference and signal probe; adjust time and voltage scales and triggering. Compare a steady level, PWM and UART. Show time units and the acquisition limit.
- **Logic analyzer:** inspect digital channels and decode supported protocols using explicit settings. Distinguish sampled edges from decoded peripheral events.
- **Debugger:** inspect execution and relevant registers without inventing reads with hardware side effects. Make stopped and running states visible.
- **Teaching overlays:** optionally highlight connected contacts, pin names, logic states, paths, registers and damage. Identify these as simulator assistance. They reveal the same circuit rather than fixing it. The core experiments must remain diagnosable with normal tools and documentation.

A basic supplied instrument lets a beginner investigate a fault before they know how to build an instrument. A player-built scope later uses the same accessible signals, subject to the limits of its own front end, ADC and firmware.

## 8. External Agents in the same lab

An external Agent can join a lab at the player's invitation. It does not need to be bundled into the game. All core learning and construction works offline without an Agent account or service.

**Reference request:** “大肥龙，帮我看看我桌上这块开发板为什么串口没有输出。”

The Agent can identify the board the player means, inspect the saved project and schematic, see the cable and pin connections, read build diagnostics, and compare TX activity with the serial monitor. It can explain where the signal stops. With permission it can edit the project, build, flash the reachable target and observe the new output. The player sees the changed source, build result, board reset and serial bytes in their own session. They can repeat the fix without the Agent.

### Collaboration contract

- A documented local interface exposes discovery, inspection, project files, build/flash/debug operations and observations without requiring control of the player's desktop.
- Access is scoped to a workspace and session. An invited Agent starts with observation only. The player separately authorizes file edits, hardware operations and wiring changes, and can see who is connected, what they did and the result. Revoking a permission blocks subsequent requests that require it.
- Player and Agent share target identities, saved files, compiler, connection rules and simulation clock. Serial observation is passive: the Agent sees a copy of the stream without consuming bytes meant for the player's monitor.
- Do not overwrite an unsaved player edit or a newer saved revision. Surface conflicts and let the player compare or retry. Make an Agent's changes inspectable and its commands reproducible.
- Agent operations obey the same physical constraints as player actions. Programming requires a reachable target and a connected programming path. An Agent cannot grant itself permissions or access arbitrary host files.

## 9. From a single board to a living desk

Projects belong to the player, not to a lesson. Save the computer's files alongside the physical workspace: part identities and positions, board assemblies, wiring, enclosures, settings, damage, flashed programs and device-specific nonvolatile data. Moving a project folder does not reflash a device. Rebuilding one project does not reset unrelated devices.

Closing a view does not stop a powered board. A persistent daemon may keep the lab running while no graphical client is attached. Distinguish a still-running session from reopening a saved, powered-down lab. A cold start restores persistent state and boots firmware; it does not promise preserved RAM or simulated execution during downtime. A documented clock component may account for elapsed wall time. Use atomic saves and report incomplete or incompatible loads instead of silently dropping work.

### Reference projects, not starting possessions

The six reference projects are available to inspect, reproduce and modify. Each comes with source, a parts list, wiring or schematic, setup instructions, test points and a modification the player can try. Opening an example must not replace a player's desk without consent.

| Project | What it adds to the player's lab |
| --- | --- |
| Programmable oscilloscope | A tool for measuring a later project's UART, PWM or audio signals |
| Serial terminal | A standalone way to interact with another board without the development computer |
| Virtual pet | A use for buttons, display, sound, persistent state and an enclosure |
| Digital synthesizer | A real-time instrument driven by physical controls and firmware |
| Radio receiver | A reason to build a transmitter and experiment with shared channels and interference |
| Homebrew-OS motherboard | An advanced target for storage, interrupts, memory management and a player-written OS |

A reference device uses the same available parts, electrical rules and programmable silicon as a player's build. The serial terminal and homebrew computer never substitute for the always-available development computer.

Players can link devices by wire or radio. On a shared radio channel, received signal strength decreases with distance and overlapping transmissions can interfere. Optional host bridges and fantasy components such as `echo_crystal`, `chrono_cell`, `entangled_pin` and `ether_sense` extend the lab. Their documentation distinguishes fictional behavior from what happens on a real bench. No introductory experiment depends on fantasy parts or host access.

## 10. Engineering boundaries

### 10.1 Ownership and execution

```text
3D workbench + in-game computer           Invited external Agent
              |                                   |
              +------ shared lab operations -------+
                              |
                Workspace, files, tools, connections
                      |                    |
             bounded build service    lab devices and instruments
                      |                    |
                 RV32 artifact -- programmer --> target flash
                                             |
                              deterministic circuit and CPU simulation
```

The same lab operations have the same effects whether the workbench hosts the simulation in-process or connects to a persistent daemon.

- **Simulation:** C++20 `bitling_sim` owns CPU execution, device state, circuits, time and signals. Keep it independent of Wyrm, Vulkan, display/audio hardware and host sockets. Supply wall time, seeded noise and external inputs explicitly for reproducible runs.
- **Workspace and tools:** the lab owns persistent files, target identity, connection state, permissions and tool results. The in-game computer is a client of these operations, not an unrestricted shell on the real machine. The host development platform is initially Linux; that is separate from the simulated Linux experience.
- **Presentation:** the Wyrm workbench renders the workspace and accepts input. The 3D monitor and its focused view, physical LEDs and inspector, and connected hardware and computer device list reflect the same underlying state.
- **Content:** a board design maps mechanical footprints and schematic nets to electrical endpoints, chip functions, firmware symbols and reference documents. A GPIO label identifies the same signal in the model, SDK and lesson.

### 10.2 Silicon and firmware

The Bitling RISC-V family comprises `BL-M0` (RV32I) for introductory control, `BL-DSP1` (RV32IMF) for signal and audio projects, and `BL-SOC1` (RV32IMA) for systems work. These identifiers describe the instruction sets targeted by the toolchain. Privilege modes, address translation and peripherals are specified separately for each chip.

The freestanding C toolchain (`clang --target=riscv32-unknown-elf`, `mold -m elf32lriscv`), startup code and SDK produce ELF32 RISC-V images. Advanced workflows also support raw images and debugger access. Bitling's boot documentation explains how its loader and startup code establish executable segments, initialized data, zeroed storage, the stack and the entry point.

The chip and package references specify the memory map, clocks, available peripherals, pin multiplexing, interrupt behavior and electrical limits. They distinguish reserved addresses from usable registers and agree with the SDK. Flash, SRAM and MMIO begin at `0x00000000`, `0x20000000` and `0x40000000` respectively on the three targets.

### 10.3 Time, measurement and limits

The simulation advances deterministically at 96,000 samples/s in quanta of 64 samples. Sampled signals can change within a quantum. Firmware timing is independent of the UI frame rate.

For example, a UART sending `HI\n` at 9,600 baud carries the bytes `0x48`, `0x49` and `0x0A`. In 8N1 framing the line idles high; each byte has a low start bit, eight data bits least-significant first, no parity and one high stop bit. At this sample rate each bit spans ten samples. A scope on TX can show the whole message even when a disconnected RX leaves the serial monitor blank.

High-speed buses may operate at transaction level. Transfers still depend on powered endpoints, signal routing and selection conditions. Instruments distinguish sampled waveforms from reconstructed activity and decoded events, and show the limits of the available timing information.

### 10.4 Safety and scope

Project source, imported desks, guest firmware and Agent requests are untrusted inputs. Confine file and compiler operations to the project and supplied SDK/toolchain. Limit time and resources. Do not execute arbitrary host shell commands, Makefile recipes, compiler plugins or paths supplied by a project. The virtual `/dev` namespace is not the real host's device directory. Real PTYs, sockets, network peers, host telemetry and debugger endpoints require explicit, scoped authorization; imported workspaces cannot grant it.

The initial game does not require transistor-level SPICE, exact analog transients, vendor-compatible binaries, silicon errata, USB packet emulation, a complete Linux VM, manufacturing-ready Gerber/KiCad export or a visual programming language.

### 10.5 Open design questions

- **Development computer:** Which commands, shell features and project formats will the computer support for the workflows in §6?
- **Shared lab:** How should the player and an Agent share control when both try to operate the same target? If permission is revoked during a build, flash or debug session, which actions can stop immediately and which need to reach a safe stopping point?
- **`BL-SOC1`:** Which privilege modes, address translation features and trap behaviors can players rely on when writing a kernel? How much of that model should the in-game manuals and debugger expose?
