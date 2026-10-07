# Dual-UART-to-Ethernet-Bridge-Remote-GPIO-Controller
Development Process & Architecture Overview
1. Initial Implementation & Compilation Fixes
The project began as an embedded dual UART-to-Ethernet bridge with remote GPIO control on the WIZnet W5500-EVB-Pico (Raspberry Pi RP2040 microcontroller paired with an onboard WIZnet W5500 SPI Ethernet controller).

The Problem: Compiling under the Arduino standard Ethernet framework yielded:

Plaintext
error: 'class EthernetServer' has no member named 'hasClient'
The .hasClient() method belongs to WiFi server classes (ESP8266/ESP32), whereas standard EthernetServer relies on .accept() or .available().

The Solution:

Replaced polling calls with non-blocking server.accept() calls to retrieve new incoming EthernetClient handles.

Implemented dead-socket detection and explicit cleanup via client.stop() to eliminate connection leaks in the W5500 hardware socket registers.

Transitioned data streaming from 1-byte-at-a-time SPI read/write loops to 64-byte stack buffers, minimizing SPI bus contention and preventing UART hardware FIFO overruns at 115200 bps.

2. Persistent Storage & Dynamic Socket Allocation
Hardcoded network and serial parameters were decoupled from the application logic to allow on-the-fly field configuration without recompilation.

EEPROM Emulation: Integrated the RP2040 Flash sector emulation layer (EEPROM.h) with a magic identifier (CONFIG_MAGIC = 0xAA55BEE6) to detect uninitialized memory on first boot and automatically populate default settings.

Stored Parameters:

Network mode flag (useDHCP), Static IP, Gateway, Subnet, DNS.

UART0/UART1 dynamic TCP listening ports and independent baud rates.

Dedicated GPIO remote control TCP port.

Administrator HTTP credentials.

Dynamic Instantiation: Converted static EthernetServer objects into dynamic pointer instances (*serverUart0, *serverUart1, *serverControl), initialized at runtime in setup() using the parameters parsed from Flash.

3. Web Interface & Real-Time GPIO Control
An embedded HTTP server running on TCP Port 80 was introduced to provide an out-of-the-box configuration dashboard without external dependencies (no internet connection, CDN, or cloud services needed).

Industrial Dark-Themed UI: Styled with a responsive, modern dark layout (#121820).

Hardware-Style Indicators: Implemented radial-gradient CSS LEDs with real-time glow effects (box-shadow) to visualize the physical electrical logic states of GP2 (IN1), GP3 (IN2), GP6 (OUT1), and GP7 (OUT2).

Direct Web Control: Added interactive toggle buttons for the output relays. Submitting an output toggle triggers an internal state change followed by an HTTP 303 See Other redirect back to / (Post/Redirect/Get pattern) to refresh and display the updated state cleanly.

4. Browser-Based OTA (Over-The-Air) Firmware Update
To enable remote software maintenance without disassembling enclosures or plugging in USB cables:

Dual-Bank Flash Updating: Utilized the Earle F. Philhower RP2040 Updater.h subsystem.

Multipart Stream Handling: Created an in-memory stream parser for HTTP POST /update that inspects Content-Type: multipart/form-data, strips boundary envelopes, and writes raw firmware binary blocks (.bin) directly into Flash via Update.write().

Lifecycle Completion: Upon successful verification (Update.end(true)), the device outputs a success page and triggers a clean hardware reboot using rp2040.reboot().

5. Security: HTTP Basic Authentication
To prevent unauthorized tampering on industrial or shared subnets:

RFC 7617 Basic Authentication: Intercepts every incoming HTTP request on Port 80 before payload parsing.

Handshake Logic: If the Authorization header is missing or invalid, the board issues an HTTP/1.1 401 Unauthorized response with WWW-Authenticate: Basic realm="W5500 Console", prompting standard browser credential dialogs.

Default Credentials: Factory default admin / admin, stored in Flash and reconfigurable directly through the web form.

6. Robust Network Architecture (DHCP + Static Fail-Safe)
To solve subnet mismatches and ensure zero-downtime access:

Subnet Alignment: Realigned default network routing to 192.168.2.16 (Gateway 192.168.2.1, Subnet 255.255.255.0).

Dual IP Acquisition:

When DHCP is selected, the device attempts an IP lease negotiation via Ethernet.begin(mac, 10000, 4000).

If the DHCP server is absent, down, or fails to respond within the 10-second timeout, the firmware automatically falls back to the configured Static IP (192.168.2.16).

Lease Maintenance: Incorporates Ethernet.maintain() inside loop() to periodically refresh dynamic IP leases during long-running deployments.
