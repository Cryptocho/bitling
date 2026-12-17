# Bitling — An Embedded Engineering Game

**Product and engineering specification · v0.3 · Supersedes v0.2**

**Agreed direction:** “B，原理+工程实践” — real principles and engineering practice, original silicon.

## 1. What the player learns to do

Bitling is a game about learning embedded engineering by building things in a persistent 3D electronics lab. A player who has never programmed a microcontroller should be able to complete a first project entirely inside the game, explain why it works, and use that knowledge to make something different.

The player starts with a development computer, a development board and a small kit. They learn to use the board, then to understand its design, then to build a system around a bare chip. Their instruments, toys, computers and radios can stay on the desk and become parts of later projects. **The Living Desk is the player's accumulated work, not the starting inventory.**

Three decisions govern the design:

- **Transfer the skill.** Reading a pinout, identifying ground, selecting a target, interpreting a compiler error and tracing a signal should be useful at a physical bench. Bitling parts have their own names, limits, registers and SDK. A player moving to another vendor will need that vendor's documentation and tools.
- **Keep cause and effect intact.** The LED lights because the running firmware drives a pin and current flows through a circuit. A lesson, UI button or Agent cannot award the effect independently of those conditions.
- **Let the player own the experiment.** Examples are editable projects. A valid alternative circuit or program works without following a prescribed sequence. Guidance and external help are optional. The result remains usable when the lesson ends.

This is a target specification. Section 11 identifies the existing implementation. The reference projects and milestones below describe how to demonstrate the design, not features already delivered.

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

Each guided project supplies a reason to build, a small set of relevant parts and documents, an observable outcome, a likely mistake the player can investigate, and a variation that tests understanding. Introduce terms when a player needs them. Explain a line of C in terms of what it changes on the desk. Use measurements and behavior for automated checks, not clicks, file equality or multiple-choice recall.

Hints progress from a question to a place to look, then a measurement, then a worked explanation. For a dark external LED: “电源灯亮了吗？” → “程序里配置的是哪个 GPIO？在排针图上找找它。” → “先让输出保持高电平。黑表笔接 GND，红表笔分别测程序指定的引脚和跳线接的引脚。” The player can decline help, repeat a test or return to free building. Do not hide a real fault behind a tutorial success state.

### 3.2 A path from user to designer

These are connected project ideas, not mandatory unlocks. A player may start with a reference project, skip ahead or build something the game never anticipated.

| What the player wants | Engineering practice | Evidence they can reuse it |
| --- | --- | --- |
| Give a board a heartbeat | Source, build, flash, reset, GPIO direction and timing | Change the rhythm and predict what survives power loss |
| Light an external indicator | Pin numbering, breadboard buses, polarity, current limiting, common ground | Move it to a different pin and diagnose an open circuit |
| Make a reliable button | Inputs, pull resistors, active-low logic, sampling and debounce | Explain an idle reading and count one action per press |
| Make a lamp breathe | Clock source, timer, PWM frequency and duty cycle | Change brightness without changing the pulse frequency; verify on a scope |
| Find out what the board is thinking | UART, framing, baud rate, serial logs and breakpoints | Recover a silent link by following TX from code to receiver |
| Put a reading on a screen | Voltage divider, ADC reference, SPI or I²C, device initialization | Distinguish a bad reading from a failed display transaction |
| Build a pocket pet or instrument | Events, interrupts, memory, storage, audio, power and enclosure fit | Keep controls responsive while updating a screen or generating sound |
| Replace the development board | Read a schematic, select a package, supply power, clock, reset and programming access | Flash and boot a player-built minimum system independently |
| Make two creations cooperate | Protocols, buffering, timing, error handling, optional RF | Reuse one device as a tool or service for another |

The first projects assume no embedded experience. Advanced projects can introduce DMA, privileged execution, virtual memory and a homebrew OS when the selected silicon supports them. A concept is ready to teach only when the relevant behavior, failure mode, reference material and means of observation agree.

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

**“真实比例” is a mechanical requirement.** A visually convincing enlarged chip on a shrunken board fails it. Board outline and thickness, hole diameter and pitch, component body and lead dimensions, package height, connectors, cable ends, tools and enclosure clearances share one physical scale. Store physical transforms in metres; present mechanical drawings and measurements in millimetres. A uniform renderer conversion is acceptable. Enlarging selected objects for readability is not.

For each buildable part, establish its nominal dimensions and mating geometry before modeling. Use manufacturer mechanical drawings or package standards for real parts. Give original Bitling parts dimensioned drawings and plausible packages. Record which drawing or design dimensions the asset follows. A photograph establishes appearance, not pitch or depth.

- A 2.54 mm header spans 22.86 mm between the first and tenth pin centres. Its pins line up with ten compatible holes without stretching the mesh. Board edges extend beyond the outer hole centres.
- An imperial 0805 resistor has a nominal 2.0 × 1.25 mm body. Its pads and body are different things. It does not plug into a breadboard like an axial resistor.
- Package orientation, pin 1, polarity marks, connector keys, contact side and mounting heights remain legible at working distance. A chip package, breakout module and development board are separate assets.
- Snapping follows the actual footprint, not a universal 2.54 mm grid. Only compatible leads and connectors mate. Reject impossible fits with a geometric explanation; allow physically possible electrical mistakes.

Use zoom, a magnifier, focus views, larger hit regions and optional labels to make tiny parts usable. They must not change dimensions, contact positions or connectivity. Support a measurement view so players and reviewers can check distances directly.

### 5.2 Asset production and review

Use **Blender 4.5** with the existing procedural `bpy` → GLB pipeline. The modeler researches real boards and parts in the browser before designing an asset family. Compare top, underside and oblique views for component density, solder mask, silkscreen, routing, exposed metal, lead forming and connector construction. Compare the result in the game at both desk and macro distances. Do not copy a board's branding or infer a hidden circuit solely from a photograph.

Keep physical dimensions, electrical terminal identities and mesh anchors consistent. Retain the existing `pin_*`, `display_*`, `led_*`, `ctrl_*`, `probe_tip`, `board_mount` and `cutout_*` conventions where applicable. A mesh index such as `pin_0` is not a datasheet pin number. Check the mapping explicitly, including underside views and rotated placements. The working contacts, not decorative geometry, determine electrical connections.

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

Illustrative session, not a requirement to implement a general shell or GNU Make:

```console
$ cd ~/projects/heartbeat
$ ls
main.c  Makefile
$ ls /dev/ttyACM*
/dev/ttyACM0
$ make
$ make flash
```

The file listing, port and results must come from session state. If a limited build front end is used, document its supported project format and targets. Never present a decorative file as controlling the build. Actual commands, paths and filenames are examples; the operations and their consequences are required.

### 6.2 Source, binary and running program

Keep **unsaved edits**, **saved source**, **build output**, **programmed flash** and **running volatile state** distinct. Make it easy to see which project, build and physical target are involved.

1. Save the project in the game workspace. Build the saved source with a real cross-compiler and linker. Provide a working starter project, startup code and SDK; let the player inspect them.
2. Present real diagnostics with source locations. Distinguish compilation, linking and programming failures. A failed build cannot silently fall back to flashing an old image. Explicitly choosing an earlier successful artifact is a different action.
3. Identify a reachable target and a compatible programming path. If two identical boards are connected, let the player distinguish them physically and by identity. Never guess from a transient port name alone.
4. Program the selected chip, report success or failure and show the actual reset/run behavior of that board. A disconnected or incompatible target cannot report success. A preflight failure leaves the old program intact.
5. Reset or power-cycle the board. Firmware remains, startup initializes volatile state, and the program can run without the programming connection if another valid supply is present. Saving source, closing the IDE or disconnecting data alone does not erase flash.

The first project should use human-visible timing. The existing fast Blink regression fixture is not the first lesson. Keep the time conversion from timer ticks to milliseconds inspectable, and distinguish a half-period from a full period.

### 6.3 The cable matters

The starter board design must document its power input, regulation, clock, reset, boot behavior, programmable LED, accessible GPIO, ground, serial path and programming/debug interface. They may be integrated or discrete. Show what the USB connector actually reaches. Model the observable effects of connection, power, enumeration and programming; USB packet-level simulation is unnecessary.

A serial port is not automatically a programmer. If the board uses an onboard probe exposing both functions, explain their separate roles. If it uses a serial bootloader, entering that boot mode matters. A power-only connection may light the power LED without exposing data. Removing a cable removes the corresponding computer endpoints. Existing open tools report disconnect rather than reading a different board that later gets the same port name.

Serial output originates in the target's UART and traverses the documented link. Debugging uses a reachable debug interface: halt, inspect, step, set a breakpoint and resume. Distinguish halting one target from pausing the simulated world. An external programmer becomes especially important when the player builds a bare-chip system.

## 7. Electrical behavior and diagnosis

### 7.1 What must be credible

Use a simplified electrical model with explicit supplies, return paths, net connectivity, drive modes, pulls, thresholds, polarity, current limits and fault states. The model must answer the questions posed by each supported experiment. A missing return cannot secretly work through global ground. An unpowered target cannot run because a scene flag says it exists.

| Situation | What the player can observe and investigate |
| --- | --- |
| Correct external LED circuit | With a 3.3 V high, a 2.0 V red LED model and 220 Ω in series, current is approximately 5.9 mA. A low output turns it off. |
| Open return or reversed LED at a safe reverse voltage | No forward current. The output can still switch. Trace the circuit with the meter; do not report a compiler error. |
| Missing current limiter | Excess current can damage the LED. Explain the modeled limit, leave a failed part open until replaced, and let the player correct the design. |
| Conflicting outputs or supply short | Report a net fault and apply documented protection. Removing the short and restoring power must have a defined recovery path. |
| Floating button input | An undriven input is not a reliable zero. A pull changes the idle state; pressing the button establishes the opposite state in the example circuit. |
| Silent serial link | Check power, reference, TX/RX routing, baud and firmware activity. A scope may see valid TX transitions while the serial monitor receives nothing. |
| Miswired display bus | Firmware can run and issue transactions while the display stays blank. Probe the relevant signals or inspect decoded traffic. |

Treat damage and protection as documented teaching models, not literal predictions for physical hardware. Avoid spurious precision. Do not teach that every LED fails at one universal current, that a floating pin is a random-number source, or that every 3.3 V input tolerates 5 V.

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

- Offer a documented local machine interface for discovery, inspection, project files, build/flash/debug operations and observations. Reuse `bitlingd` and `bitlingctl` where useful. Screen scraping or taking over the player's desktop is not required.
- Bind access to a specific workspace and session. Start with observation; distinguish permission to change files, operate hardware or change wiring. Show who is connected, what they did and the result. The player can revoke access.
- Player and Agent use the same target identities, saved files, compiler, connection rules and simulation clock. Do not create a second copy of the lab. A serial observer must not silently consume bytes meant for the player's monitor.
- Do not overwrite an unsaved player edit or a newer saved revision. Surface conflicts and let the player compare or retry. Make an Agent's changes inspectable and its commands reproducible.
- A collaboration session cannot bypass a missing cable, silently patch flash, reveal a hidden solution, grant itself new permissions or access arbitrary host files. Developer fixture controls and privileged simulator inspection are separate from ordinary lab operations.

## 9. From a single board to a living desk

Projects belong to the player, not to a lesson. Save the computer's files alongside the physical workspace: part identities and positions, board assemblies, wiring, enclosures, settings, damage, flashed programs and device-specific nonvolatile data. Moving a project folder does not reflash a device. Rebuilding one project does not reset unrelated devices.

Closing a view does not stop a powered board. A persistent daemon may keep the lab running while no graphical client is attached. Distinguish a still-running session from reopening a saved, powered-down lab. A cold start restores persistent state and boots firmware; it does not promise preserved RAM or simulated execution during downtime. A documented clock component may account for elapsed wall time. Use atomic saves and report incomplete or incompatible loads instead of silently dropping work.

### Reference projects, not starting possessions

Keep the six existing demonstrations as regression fixtures and develop them into inspectable, reproducible projects. Each project needs source, parts list, wiring or schematic, setup instructions, test points and a modification the player can try. Opening an example must not replace a player's desk without consent.

| Project | What it adds to the player's lab |
| --- | --- |
| Programmable oscilloscope | A tool for measuring a later project's UART, PWM or audio signals |
| Serial terminal | A standalone way to interact with another board without the development computer |
| Virtual pet | A use for buttons, display, sound, persistent state and an enclosure |
| Digital synthesizer | A real-time instrument driven by physical controls and firmware |
| Radio receiver | A reason to build a transmitter and experiment with shared channels and interference |
| Homebrew-OS motherboard | An advanced target for storage, interrupts, memory management and a player-written OS |

A reference device uses the same available parts, electrical rules and programmable silicon as a player's build. The serial terminal and homebrew computer never substitute for the always-available development computer.

Optional advanced play retains wired links, shared RF, host bridges and fantasy components such as `echo_crystal`, `chrono_cell`, `entangled_pin` and `ether_sense`. Label nonphysical behavior and explain what would differ on a real bench. No introductory experiment depends on fantasy parts or host access. The player can build a useful lab without them.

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

These are responsibilities, not a requirement for a process per box. Retain the in-process workbench path and the persistent daemon where appropriate. Headless tests and interactive clients must exercise the same state transitions.

- **Simulation:** C++20 `bitling_sim` owns CPU execution, device state, circuits, time and signals. Keep it independent of Wyrm, Vulkan, display/audio hardware and host sockets. Supply wall time, seeded noise and external inputs explicitly for reproducible runs.
- **Workspace and tools:** the lab owns persistent files, target identity, connection state, permissions and tool results. The in-game computer is a client of these operations, not an unrestricted shell on the real machine. The host development platform is initially Linux; that is separate from the simulated Linux experience.
- **Presentation:** the Wyrm workbench renders the actual workspace and accepts input. Use the same state for the 3D monitor and its focused view, physical LEDs and inspector, and connected hardware and computer device list. Do not encode a second electrical model in the UI.
- **Content:** a board design connects mechanical footprints, schematic nets, electrical endpoints, chip functions, firmware symbols and reference documents. Keep a checkable mapping across them. The same GPIO must not silently acquire different meanings in the model, SDK and lesson.

### 10.2 Silicon and firmware

Retain the original RISC-V family: `BL-M0` for introductory control, `BL-DSP1` for signal and audio projects, and `BL-SOC1` for systems work. Keep the existing RV32I, RV32IMF and RV32IMA toolchain profiles respectively. A profile is not a claim of full vendor or hardware certification.

Use the real freestanding C toolchain (`clang --target=riscv32-unknown-elf`, `mold -m elf32lriscv`), startup code and SDK as the first supported path. Build actual ELF32 RISC-V images. Retain raw images and debugger access for appropriate advanced workflows. The virtual boot mechanism and startup code must document how executable segments, initialized data, zeroed storage, stack and entry point are established. Do not present a simplified loader as universal MCU boot behavior.

Publish the supported memory map, clocks, peripheral availability, pin multiplexing, interrupt behavior and electrical limits per chip and package. Preserve the existing flash, SRAM and MMIO regions beginning at `0x00000000`, `0x20000000` and `0x40000000` for existing targets. Use SDK definitions and executable tests to verify the manuals. Do not advertise a peripheral merely because an address or enum has been reserved.

### 10.3 Time, measurement and limits

Retain the deterministic 96,000 samples/s time base with 64 samples per quantum. At 9,600 baud this gives ten samples per bit. Preserve sub-quantum transitions where the simulator supports them. UI frame rate must not set firmware timing.

For high-speed buses, a validated transaction model is acceptable. Require the correct powered endpoints, signal routing and selection conditions. A representative activity trace is not a captured high-frequency waveform. Mark reconstructed activity, decoded events, sampling limits and unsupported measurements explicitly. Do not infer exact physical timing from a transaction shortcut.

Continue testing multi-board execution, independent firmware state, audio, shared RF collisions and attenuation, and persistence. The six-device 1080p real-time target remains at least 60 fps on a suitable modern development desktop with average simulation CPU use below half the available cores. Record hardware, scene, build and whether a run is interactive or offscreen. This is an engineering regression target, not a substitute for playtesting.

### 10.4 Safety and scope

Project source, imported desks, guest firmware and Agent requests are untrusted inputs. Confine file and compiler operations to the project and supplied SDK/toolchain. Limit time and resources. Do not execute arbitrary host shell commands, Makefile recipes, compiler plugins or paths supplied by a project. The virtual `/dev` namespace is not the real host's device directory. Real PTYs, sockets, network peers, host telemetry and debugger endpoints require explicit, scoped authorization; imported workspaces cannot grant it.

The initial game does not require transistor-level SPICE, exact analog transients, vendor-compatible binaries, silicon errata, USB packet emulation, a complete Linux VM, manufacturing-ready Gerber/KiCad export or a visual programming language. These exclusions do not excuse a false result in a supported lesson. If a phenomenon is not modeled well enough, narrow the lesson and state the limitation.

## 11. Starting point and migration

The v0.2 milestones established a technical foundation. They did not establish that a beginner can learn embedded development in the game. At baseline `2e8bb21`:

| Existing foundation | Work needed for the new product |
| --- | --- |
| [Simulation](src/sim/) and [circuit layout](src/sim/circuit.hpp) with CPU profiles, parts, pads, connections and faults | Separate substrate, chip instance and board design. The existing `Board` carries a chip and power state; a blank substrate must not acquire an implicit running CPU. Verify supply and return behavior for each lesson. |
| [Firmware builds](firmware/CMakeLists.txt), [SDK](firmware/sdk/) and [example sources](firmware/boards/) | Move the development loop into the player's workspace. Make source, build, programming and execution independently observable. Keep developer fixtures separate from beginner projects. |
| [Daemon, CLI, persistence and debug facilities](src/daemon/) | Expose a shared development session, visible device connections and scoped collaboration. A direct fixture flash is not evidence of in-game programming. |
| [Workbench](src/workbench/), [Blender generators](tools/blender/) and [component assets](assets/components/) | Audit actual scale, fit and pin mapping. Add the computer, starter board, breadboard, cables, instruments and reference views. Existing GLBs are not presumed dimensionally certified. |
| [Tests](tests/) and the six-device showcase | Preserve regressions while adding end-to-end player tests, independent transfer challenges and human playtests. |

Evolve these pieces in place. Preserve existing projects and fixtures where their meaning is clear. When an older layout cannot express a new physical requirement, identify it as a legacy fixture or migrate it explicitly; never silently reinterpret the player's wiring. Do not require a general PCB editor or a rewrite of every advanced device before the first learning loop is playable.

Continue using Wyrm for presentation and Blender 4.5 for hardware assets. Record every newly encountered Wyrm defect or development inconvenience in [WYRM_NOTES.md](WYRM_NOTES.md) as it occurs, including the observed impact, reproduction context and workaround if known. Separate verified defects from limitations and provisional observations. Do not copy an obsolete engine gap list into this specification.

## 12. Delivery order and acceptance

The following slices replace the old showcase-first milestone order. Each ends in something a player can do. Keep the headless regression suite alongside interactive checks; neither alone establishes learning.

### Lab 1 — First independent firmware change

Deliver the true-scale starter board and cable, in-game computer, quick start, editable C project, real build and connected programming path together. Use a supplied board design before generalizing board creation.

- Start in a clean workspace with no external editor, Agent or real terminal. Complete the heartbeat sequence in §2. Verify a 1 Hz then 5 Hz full cycle from the simulated signal, not by counting rendered frames.
- Introduce a syntax error. Follow the real diagnostic to the source, repair it and rebuild. Confirm the previous program continues until a successful flash.
- Unplug before programming; observe endpoint loss and a failed attempt. Reconnect, program and power-cycle. With two identical boards present, only the selected one changes.
- Verify board thickness, header span, chip footprint, connector mating and indicator positions against the drawing. Inspect both faces at desk and macro scale.
- A beginner can explain why changing a file alone did not change the LED and produce a new pattern without copying a finished solution.

### Lab 2 — First circuit and first diagnosis

Deliver the breadboard, passives, pushbutton, meter, diagrams and external-LED challenge.

- Build the safe 220 Ω circuit. Hold the output high, measure the voltage across the resistor and use `I = V / R` to check the expected current. Move to another pin and a different breadboard row. Verify that equivalent correct arrangements work.
- Independently test a reversed LED, an open return, a wrong GPIO and a missing resistor. Compare voltage and continuity observations, repair the cause and replace a damaged part when necessary. A correct fix restores operation without resetting the lesson.
- Demonstrate a floating input and a stable pulled input. A player can explain the idle and pressed levels without relying on a colored overlay.

### Lab 3 — Shared debugging session

Deliver the serial monitor, accessible debug path and external Agent connection to the same lab.

- Transmit `HI\n` at 9,600 baud, 8N1. Compare actual received bytes with the measured idle, start, data and stop bits. Break the receive path; TX activity remains while the monitor is silent.
- Invite an external Agent with observation access. It can locate the fault but cannot edit, flash or rewire. Grant the appropriate access, make a visible correction and verify output from both clients. A conflicting source edit is not lost. Revoke access and confirm further operations fail.
- Set a breakpoint, inspect state, step and resume. Another powered board continues to run. Repeat the investigation without an Agent.

### Lab 4 — Build a board rather than use one

Deliver progressively richer projects, soldering, the bare-chip minimum system and an external programming route.

- Use a schematic to identify what the original development board provided. Assemble the documented minimum system on an appropriate substrate with no hidden MCU or implicit programmer. Verify that removing a required supply or holding reset prevents execution.
- Program through the actual connection, disconnect the programmer, boot from independent power and drive a peripheral. Inspect both sides and verify enclosure fit without displacing contacts.
- Use a player-built instrument to diagnose a second project. Confirm that a wiring error is visible in measurements and that high-speed transaction views do not masquerade as sampled waveforms.

### Lab 5 — A desk worth returning to

Deliver reusable reference projects, persistent multi-device play and optional advanced components.

- Build or modify two independent devices, connect them and demonstrate a useful exchange. Close the view, reattach and verify continuity while the daemon runs. Separately test a cold restart and the documented persistence of files, wiring, firmware and nonvolatile state.
- Reproduce a reference device from its parts and source, then change its behavior. Verify there is no showcase-only shortcut. Retain the six-device performance, screen, audio, RF and headless regressions.

### Final learning check

Observe a new player without coaching from the developer. Let them use the in-game references. Ask them to make a small change they have not seen before, predict the outcome, investigate a deliberately introduced fault and explain the evidence for their fix. Record where they become stuck, what they believe happened and which tools helped. A scripted walkthrough, a green test suite or a solution supplied by an Agent cannot establish this result.

**Bitling succeeds when the player can look at a new board, ask the right questions, find the answers in its documentation and make it do something of their own.**
