#include <SPI.h>
#include <Ethernet.h>
#include <EEPROM.h>
#include <Updater.h>

// Hardware pin definitions
constexpr uint8_t PIN_UART0_TX = 0;
constexpr uint8_t PIN_UART0_RX = 1;
constexpr uint8_t PIN_UART1_TX = 4;
constexpr uint8_t PIN_UART1_RX = 5;

constexpr uint8_t PIN_IN1  = 2;
constexpr uint8_t PIN_IN2  = 3;
constexpr uint8_t PIN_OUT1 = 6;
constexpr uint8_t PIN_OUT2 = 7;

constexpr uint8_t W5500_CS_PIN = 17;

// Persistent Configuration Structure
constexpr uint32_t CONFIG_MAGIC = 0xAA55BEE6;

struct DeviceConfig {
    uint32_t magic;
    uint8_t  useDHCP;        // 1 = DHCP, 0 = Static IP
    uint8_t  ip[4];
    uint8_t  gateway[4];
    uint8_t  subnet[4];
    uint8_t  dns[4];
    uint16_t uart0Port;
    uint16_t uart1Port;
    uint16_t controlPort;
    uint32_t uart0Baud;
    uint32_t uart1Baud;
    char     authUser[16];
    char     authPass[16];
};

DeviceConfig config;

// Dynamic TCP Server pointers
EthernetServer* serverUart0   = nullptr;
EthernetServer* serverUart1   = nullptr;
EthernetServer* serverControl = nullptr;
EthernetServer  serverWeb(80);

EthernetClient clientUart0;
EthernetClient clientUart1;
EthernetClient clientControl;

byte mac[] = { 0xDE, 0xAD, 0xBE, 0xEF, 0xFE, 0xED };

const char* FIRMWARE_VERSION = "1.4.0";

// Base64 encoding table
static const char b64_table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

String base64Encode(const String& input) {
    String output = "";
    int val = 0, valb = -6;
    for (char c : input) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            output += b64_table[(val >> valb) & 0x3F];
            valb -= 6;
        }
    }
    if (valb > -6) output += b64_table[((val << 8) >> (valb + 8)) & 0x3F];
    while (output.length() % 4) output += '=';
    return output;
}

void loadDefaults() {
    config.magic = CONFIG_MAGIC;
    config.useDHCP = 0; // Default to Static IP for reliability
    config.ip[0] = 192; config.ip[1] = 168; config.ip[2] = 2; config.ip[3] = 16;
    config.gateway[0] = 192; config.gateway[1] = 168; config.gateway[2] = 2; config.gateway[3] = 1;
    config.subnet[0] = 255;  config.subnet[1] = 255;  config.subnet[2] = 255;  config.subnet[3] = 0;
    config.dns[0] = 8;       config.dns[1] = 8;       config.dns[2] = 8;       config.dns[3] = 8;
    config.uart0Port   = 5001;
    config.uart1Port   = 5002;
    config.controlPort = 5003;
    config.uart0Baud   = 115200;
    config.uart1Baud   = 115200;
    strncpy(config.authUser, "admin", sizeof(config.authUser));
    strncpy(config.authPass, "admin", sizeof(config.authPass));
}

void initConfig() {
    EEPROM.begin(sizeof(DeviceConfig));
    EEPROM.get(0, config);

    if (config.magic != CONFIG_MAGIC) {
        loadDefaults();
        EEPROM.put(0, config);
        EEPROM.commit();
    }
}

void saveConfig() {
    EEPROM.put(0, config);
    EEPROM.commit();
}

String getParamValue(const String& body, const String& key) {
    int startIdx = body.indexOf(key + "=");
    if (startIdx == -1) return "";
    startIdx += key.length() + 1;
    int endIdx = body.indexOf('&', startIdx);
    if (endIdx == -1) endIdx = body.length();
    return body.substring(startIdx, endIdx);
}

void parseIpString(const String& str, uint8_t* outBytes) {
    int parts[4] = {0, 0, 0, 0};
    if (sscanf(str.c_str(), "%d.%d.%d.%d", &parts[0], &parts[1], &parts[2], &parts[3]) == 4) {
        for (int i = 0; i < 4; i++) {
            outBytes[i] = (uint8_t)parts[i];
        }
    }
}

bool processFirmwareUpload(EthernetClient& client, int totalLength, const String& boundary) {
    bool inHeaders = true;
    String headerLine = "";
    int bytesRead = 0;

    while (client.connected() && inHeaders && bytesRead < totalLength) {
        if (client.available()) {
            char c = client.read();
            bytesRead++;
            if (c == '\n') {
                if (headerLine.startsWith("Content-Type: application/octet-stream") || headerLine.length() == 0) {
                    inHeaders = false;
                    break;
                }
                headerLine = "";
            } else if (c != '\r') {
                headerLine += c;
            }
        }
    }

    size_t updateSize = totalLength - bytesRead;
    if (!Update.begin(updateSize)) {
        return false;
    }

    uint8_t streamBuf[256];
    int remaining = updateSize;

    while (client.connected() && remaining > 0) {
        int avail = client.available();
        if (avail > 0) {
            int toRead = min(avail, (int)sizeof(streamBuf));
            int actual = client.read(streamBuf, toRead);
            if (actual > 0) {
                Update.write(streamBuf, actual);
                remaining -= actual;
            }
        }
    }

    return Update.end(true);
}

void handleWebServer() {
    EthernetClient client = serverWeb.accept();
    if (!client) return;

    String currentLine = "";
    String requestLine = "";
    String authHeader = "";
    String contentType = "";
    String boundary = "";
    int contentLength = 0;
    bool readingBody = false;

    String expectedAuth = "Basic " + base64Encode(String(config.authUser) + ":" + String(config.authPass));

    uint32_t timeout = millis() + 2000;
    while (client.connected() && millis() < timeout) {
        if (client.available()) {
            char c = client.read();

            if (!readingBody) {
                if (c == '\n') {
                    if (currentLine.length() == 0) {
                        // Check Basic Auth
                        if (authHeader != expectedAuth) {
                            client.println("HTTP/1.1 401 Unauthorized");
                            client.println("WWW-Authenticate: Basic realm=\"W5500 Console\"");
                            client.println("Content-Type: text/html");
                            client.println("Connection: close");
                            client.println();
                            client.println("<!DOCTYPE html><html><body style='background:#121820;color:#ff5252;font-family:sans-serif;text-align:center;padding:50px;'>");
                            client.println("<h2>401 Unauthorized</h2><p>Authentication required.</p></body></html>");
                            break;
                        }

                        if (requestLine.startsWith("POST")) {
                            readingBody = true;
                        } else {
                            client.println("HTTP/1.1 200 OK");
                            client.println("Content-Type: text/html");
                            client.println("Connection: close");
                            client.println();

                            client.println("<!DOCTYPE html><html lang='en'><head><meta charset='utf-8'>");
                            client.println("<title>W5500-EVB-Pico Console</title>");
                            client.println("<style>");
                            client.println("body{font-family:'Segoe UI',Roboto,Helvetica,Arial,sans-serif;margin:0;padding:24px;background:#121820;color:#e1e7ec;}");
                            client.println(".container{max-width:680px;margin:auto;}");
                            client.println(".header{display:flex;align-items:center;justify-content:space-between;margin-bottom:20px;border-bottom:1px solid #233040;padding-bottom:12px;}");
                            client.println(".header h1{margin:0;font-size:22px;color:#00e5ff;letter-spacing:0.5px;}");
                            client.println(".card{background:#1c2430;border:1px solid #2c394b;border-radius:10px;padding:20px;margin-bottom:20px;box-shadow:0 4px 14px rgba(0,0,0,0.35);}");
                            client.println(".card-title{font-size:15px;text-transform:uppercase;color:#8ba3bc;letter-spacing:1px;margin-top:0;margin-bottom:15px;}");
                            
                            client.println(".io-grid{display:grid;grid-template-columns:1fr 1fr;gap:15px;}");
                            client.println(".io-box{background:#151b24;border:1px solid #222d3d;border-radius:8px;padding:14px;display:flex;align-items:center;justify-content:space-between;}");
                            client.println(".io-label{font-weight:bold;font-size:14px;color:#c0cfdf;}");
                            client.println(".io-sub{font-size:11px;color:#5d7285;}");
                            
                            client.println(".led{width:18px;height:18px;border-radius:50%;display:inline-block;margin-right:10px;vertical-align:middle;}");
                            client.println(".led-on{background:radial-gradient(circle at 6px 6px, #a3ffc7, #00e676 60%, #008744);box-shadow:0 0 12px #00e676, 0 0 4px #00e676;}");
                            client.println(".led-off{background:radial-gradient(circle at 6px 6px, #6e3535, #3a1515 70%);border:1px solid #4a1d1d;}");
                            
                            client.println(".badge{padding:3px 8px;border-radius:4px;font-size:11px;font-weight:bold;}");
                            client.println(".badge-on{background:#00391d;color:#00e676;border:1px solid #008744;}");
                            client.println(".badge-off{background:#2a1b1b;color:#ff6b6b;border:1px solid #5a2626;}");
                            client.println("button{cursor:pointer;font-weight:bold;border:none;border-radius:6px;padding:8px 14px;transition:0.2s;}");
                            client.println(".btn-turn-on{background:#00c853;color:#000;box-shadow:0 0 8px rgba(0,200,83,0.3);}");
                            client.println(".btn-turn-on:hover{background:#00e676;}");
                            client.println(".btn-turn-off{background:#d50000;color:#fff;box-shadow:0 0 8px rgba(213,0,0,0.3);}");
                            client.println(".btn-turn-off:hover{background:#ff1744;}");
                            client.println(".btn-save{background:#0288d1;color:#fff;padding:10px 18px;width:100%;margin-top:15px;font-size:15px;}");
                            client.println(".btn-save:hover{background:#03a9f4;}");
                            client.println(".btn-ota{background:#7b1fa2;color:#fff;padding:10px 18px;width:100%;margin-top:12px;font-size:14px;}");
                            client.println(".btn-ota:hover{background:#9c27b0;}");
                            
                            client.println("label{font-size:13px;color:#8ba3bc;display:block;margin-top:10px;font-weight:600;}");
                            client.println("input[type=text],input[type=password],input[type=number]{width:100%;background:#131821;border:1px solid #2b394b;border-radius:5px;padding:9px;color:#fff;box-sizing:border-box;margin-top:4px;outline:none;}");
                            client.println(".dhcp-group{background:#151b24;padding:12px;border-radius:6px;border:1px solid #253344;margin-top:10px;}");
                            client.println(".dhcp-group label{display:inline-block;margin:0 15px 0 6px;cursor:pointer;color:#e1e7ec;}");
                            client.println("input[type=file]{margin-top:10px;background:#151b24;padding:8px;border:1px dashed #3a4b60;border-radius:6px;width:100%;box-sizing:border-box;color:#a2b4c7;}");
                            client.println("</style></head><body><div class='container'>");

                            // Header
                            IPAddress currentActiveIP = Ethernet.localIP();
                            client.println("<div class='header'><div><h1>W5500-EVB-Pico Console</h1>");
                            client.print("<span style='font-size:11px;color:#78909c;'>IP: " + currentActiveIP.toString() + " | FW: v" + FIRMWARE_VERSION + "</span></div>");
                            client.println("<span style='font-size:12px;color:#00e5ff;background:#0d3644;padding:4px 8px;border-radius:4px;'>ONLINE</span></div>");

                            // Inputs
                            client.println("<div class='card'><h3 class='card-title'>Digital Inputs</h3><div class='io-grid'>");
                            bool in1State = (digitalRead(PIN_IN1) == HIGH);
                            client.println("<div class='io-box'><div><span class='led " + String(in1State ? "led-on" : "led-off") + "'></span>");
                            client.println("<span class='io-label'>INPUT 1</span><div class='io-sub'>GP2</div></div>");
                            client.println("<span class='badge " + String(in1State ? "badge-on" : "badge-off") + "'>" + (in1State ? "HIGH" : "LOW") + "</span></div>");

                            bool in2State = (digitalRead(PIN_IN2) == HIGH);
                            client.println("<div class='io-box'><div><span class='led " + String(in2State ? "led-on" : "led-off") + "'></span>");
                            client.println("<span class='io-label'>INPUT 2</span><div class='io-sub'>GP3</div></div>");
                            client.println("<span class='badge " + String(in2State ? "badge-on" : "badge-off") + "'>" + (in2State ? "HIGH" : "LOW") + "</span></div>");
                            client.println("</div></div>");

                            // Outputs
                            client.println("<div class='card'><h3 class='card-title'>Digital Outputs</h3><div class='io-grid'>");
                            bool out1State = (digitalRead(PIN_OUT1) == HIGH);
                            client.println("<div class='io-box'><div><span class='led " + String(out1State ? "led-on" : "led-off") + "'></span>");
                            client.println("<span class='io-label'>OUTPUT 1</span><div class='io-sub'>GP6</div></div>");
                            client.print("<form method='POST' action='/gpio' style='margin:0;'>");
                            client.print("<input type='hidden' name='pin' value='OUT1'><input type='hidden' name='val' value='" + String(out1State ? "0" : "1") + "'>");
                            client.print("<button class='" + String(out1State ? "btn-turn-off" : "btn-turn-on") + "'>");
                            client.print(out1State ? "Turn OFF" : "Turn ON");
                            client.println("</button></form></div>");

                            bool out2State = (digitalRead(PIN_OUT2) == HIGH);
                            client.println("<div class='io-box'><div><span class='led " + String(out2State ? "led-on" : "led-off") + "'></span>");
                            client.println("<span class='io-label'>OUTPUT 2</span><div class='io-sub'>GP7</div></div>");
                            client.print("<form method='POST' action='/gpio' style='margin:0;'>");
                            client.print("<input type='hidden' name='pin' value='OUT2'><input type='hidden' name='val' value='" + String(out2State ? "0" : "1") + "'>");
                            client.print("<button class='" + String(out2State ? "btn-turn-off" : "btn-turn-on") + "'>");
                            client.print(out2State ? "Turn OFF" : "Turn ON");
                            client.println("</button></form></div>");
                            client.println("</div></div>");

                            // Network & Security Form
                            client.println("<div class='card'><h3 class='card-title'>Network & Security Configuration</h3>");
                            client.println("<form method='POST' action='/save'>");

                            // IP Mode Selection (Static vs DHCP)
                            client.println("<label>IP Configuration Mode</label>");
                            client.println("<div class='dhcp-group'>");
                            client.print("<input type='radio' id='ip_static' name='dhcp' value='0' " + String(config.useDHCP == 0 ? "checked" : "") + ">");
                            client.print("<label for='ip_static'>Static IP</label>");
                            client.print("<input type='radio' id='ip_dhcp' name='dhcp' value='1' " + String(config.useDHCP == 1 ? "checked" : "") + ">");
                            client.print("<label for='ip_dhcp'>DHCP (Automatic)</label>");
                            client.println("</div>");

                            char ipBuf[16];
                            snprintf(ipBuf, sizeof(ipBuf), "%d.%d.%d.%d", config.ip[0], config.ip[1], config.ip[2], config.ip[3]);
                            client.print("<label>Static IP Address (Fallback if DHCP fails)</label><input type='text' name='ip' value='"); client.print(ipBuf); client.println("'>");

                            snprintf(ipBuf, sizeof(ipBuf), "%d.%d.%d.%d", config.gateway[0], config.gateway[1], config.gateway[2], config.gateway[3]);
                            client.print("<label>Gateway</label><input type='text' name='gw' value='"); client.print(ipBuf); client.println("'>");

                            snprintf(ipBuf, sizeof(ipBuf), "%d.%d.%d.%d", config.subnet[0], config.subnet[1], config.subnet[2], config.subnet[3]);
                            client.print("<label>Subnet Mask</label><input type='text' name='sub' value='"); client.print(ipBuf); client.println("'>");

                            client.print("<label>Admin Username</label><input type='text' name='user' value='"); client.print(config.authUser); client.println("'>");
                            client.print("<label>Admin Password</label><input type='password' name='pass' value='"); client.print(config.authPass); client.println("'>");

                            client.print("<label>UART0 TCP Port</label><input type='number' name='u0p' value='"); client.print(config.uart0Port); client.println("'>");
                            client.print("<label>UART0 Baud</label><input type='number' name='u0b' value='"); client.print(config.uart0Baud); client.println("'>");

                            client.print("<label>UART1 TCP Port</label><input type='number' name='u1p' value='"); client.print(config.uart1Port); client.println("'>");
                            client.print("<label>UART1 Baud</label><input type='number' name='u1b' value='"); client.print(config.uart1Baud); client.println("'>");

                            client.print("<label>Control Port</label><input type='number' name='cp' value='"); client.print(config.controlPort); client.println("'>");
                            client.println("<button class='btn-save' type='submit'>Save & Apply</button></form></div>");

                            // OTA Firmware Update
                            client.println("<div class='card'><h3 class='card-title'>Firmware Update (OTA)</h3>");
                            client.println("<form method='POST' action='/update' enctype='multipart/form-data'>");
                            client.println("<label>Select Compiled Binary (.bin):</label>");
                            client.println("<input type='file' name='update' accept='.bin' required>");
                            client.println("<button class='btn-ota' type='submit'>Upload & Flash Firmware</button>");
                            client.println("</form></div>");

                            client.println("</div></body></html>");
                            break;
                        }
                    } else {
                        if (requestLine.length() == 0) requestLine = currentLine;
                        if (currentLine.startsWith("Authorization: ")) {
                            authHeader = currentLine.substring(15);
                            authHeader.trim();
                        } else if (currentLine.startsWith("Content-Length: ")) {
                            contentLength = currentLine.substring(16).toInt();
                        } else if (currentLine.startsWith("Content-Type: ")) {
                            contentType = currentLine.substring(14);
                            int bIdx = contentType.indexOf("boundary=");
                            if (bIdx != -1) {
                                boundary = contentType.substring(bIdx + 9);
                                boundary.trim();
                            }
                        }
                        currentLine = "";
                    }
                } else if (c != '\r') {
                    currentLine += c;
                }
            } else {
                // Handling POST /update (Firmware Upload)
                if (requestLine.indexOf("/update") != -1) {
                    bool ok = processFirmwareUpload(client, contentLength, boundary);
                    client.println("HTTP/1.1 200 OK");
                    client.println("Content-Type: text/html");
                    client.println("Connection: close");
                    client.println();
                    client.println("<!DOCTYPE html><html><body style='background:#121820;color:#fff;font-family:sans-serif;text-align:center;padding:50px;'>");
                    if (ok) {
                        client.println("<h2 style='color:#00e676;'>Firmware Flashed Successfully!</h2><p>Rebooting device...</p>");
                    } else {
                        client.println("<h2 style='color:#ff1744;'>Firmware Update Failed!</h2><p>Check serial logs.</p>");
                    }
                    client.println("</body></html>");
                    client.stop();

                    if (ok) {
                        delay(1000);
                        rp2040.reboot();
                    }
                    return;
                }

                // Handling Form Post Data
                String postBody = "";
                postBody.reserve(contentLength + 1);
                postBody += c;
                while (client.available() && postBody.length() < (unsigned int)contentLength) {
                    postBody += (char)client.read();
                }

                if (requestLine.indexOf("/gpio") != -1) {
                    String pin = getParamValue(postBody, "pin");
                    String val = getParamValue(postBody, "val");

                    if (pin == "OUT1") digitalWrite(PIN_OUT1, val == "1" ? HIGH : LOW);
                    else if (pin == "OUT2") digitalWrite(PIN_OUT2, val == "1" ? HIGH : LOW);

                    client.println("HTTP/1.1 303 See Other");
                    client.println("Location: /");
                    client.println("Connection: close");
                    client.println();
                    break;
                }

                if (requestLine.indexOf("/save") != -1) {
                    String valDhcp = getParamValue(postBody, "dhcp");
                    String valUser = getParamValue(postBody, "user");
                    String valPass = getParamValue(postBody, "pass");
                    String valIp   = getParamValue(postBody, "ip");
                    String valGw   = getParamValue(postBody, "gw");
                    String valSub  = getParamValue(postBody, "sub");
                    String valU0p  = getParamValue(postBody, "u0p");
                    String valU0b  = getParamValue(postBody, "u0b");
                    String valU1p  = getParamValue(postBody, "u1p");
                    String valU1b  = getParamValue(postBody, "u1b");
                    String valCp   = getParamValue(postBody, "cp");

                    config.useDHCP = (valDhcp == "1") ? 1 : 0;

                    if (valUser.length() > 0) strncpy(config.authUser, valUser.c_str(), sizeof(config.authUser));
                    if (valPass.length() > 0) strncpy(config.authPass, valPass.c_str(), sizeof(config.authPass));

                    if (valIp.length() > 0)  parseIpString(valIp, config.ip);
                    if (valGw.length() > 0)  parseIpString(valGw, config.gateway);
                    if (valSub.length() > 0) parseIpString(valSub, config.subnet);
                    if (valU0p.length() > 0) config.uart0Port   = valU0p.toInt();
                    if (valU0b.length() > 0) config.uart0Baud   = valU0b.toInt();
                    if (valU1p.length() > 0) config.uart1Port   = valU1p.toInt();
                    if (valU1b.length() > 0) config.uart1Baud   = valU1b.toInt();
                    if (valCp.length() > 0)  config.controlPort = valCp.toInt();

                    saveConfig();

                    client.println("HTTP/1.1 200 OK");
                    client.println("Content-Type: text/html");
                    client.println("Connection: close");
                    client.println();
                    client.println("<!DOCTYPE html><html><body style='background:#121820;color:#00e5ff;font-family:sans-serif;text-align:center;padding:50px;'>");
                    client.println("<h2>Settings Saved</h2><p style='color:#e1e7ec;'>Rebooting with new network parameters...</p></body></html>");
                    client.stop();

                    delay(500);
                    rp2040.reboot();
                    return;
                }
            }
        }
    }
    client.stop();
}

void setup() {
    Serial.begin(115200);

    initConfig();

    pinMode(PIN_IN1, INPUT_PULLUP);
    pinMode(PIN_IN2, INPUT_PULLUP);

    pinMode(PIN_OUT1, OUTPUT);
    pinMode(PIN_OUT2, OUTPUT);
    digitalWrite(PIN_OUT1, LOW);
    digitalWrite(PIN_OUT2, LOW);

    // Hardware UARTs
    Serial1.setRX(PIN_UART0_RX);
    Serial1.setTX(PIN_UART0_TX);
    Serial1.begin(config.uart0Baud);

    Serial2.setRX(PIN_UART1_RX);
    Serial2.setTX(PIN_UART1_TX);
    Serial2.begin(config.uart1Baud);

    // Initialize W5500 SPI Chip Select
    Ethernet.init(W5500_CS_PIN);

    // Prepare Fallback Static Network Settings
    IPAddress staticIp(config.ip[0], config.ip[1], config.ip[2], config.ip[3]);
    IPAddress staticGw(config.gateway[0], config.gateway[1], config.gateway[2], config.gateway[3]);
    IPAddress staticSub(config.subnet[0], config.subnet[1], config.subnet[2], config.subnet[3]);
    IPAddress staticDns(config.dns[0], config.dns[1], config.dns[2], config.dns[3]);

    bool networkReady = false;

    // DHCP or Static IP Boot Sequence
    if (config.useDHCP == 1) {
        Serial.println("[NET] Requesting IP via DHCP...");
        // Non-blocking timeout for DHCP (approx 10 seconds)
        if (Ethernet.begin(mac, 10000, 4000) != 0) {
            Serial.print("[NET] DHCP Assigned IP: ");
            Serial.println(Ethernet.localIP());
            networkReady = true;
        } else {
            Serial.println("[NET] DHCP Failed or Timed Out! Falling back to Static IP...");
        }
    }

    if (!networkReady) {
        // Apply Static IP configuration
        Ethernet.begin(mac, staticIp, staticDns, staticGw, staticSub);
        Serial.print("[NET] Static IP Assigned: ");
        Serial.println(Ethernet.localIP());
    }

    // Dynamic TCP servers
    serverUart0   = new EthernetServer(config.uart0Port);
    serverUart1   = new EthernetServer(config.uart1Port);
    serverControl = new EthernetServer(config.controlPort);

    serverUart0->begin();
    serverUart1->begin();
    serverControl->begin();
    serverWeb.begin();
}

void loop() {
    uint8_t ioBuffer[64];

    // Maintain DHCP Lease if enabled
    if (config.useDHCP == 1) {
        Ethernet.maintain();
    }

    // HTTP Web Interface
    handleWebServer();

    // -------------------------------------------------------------
    // Bridge 1: UART0 (Serial1)
    // -------------------------------------------------------------
    EthernetClient newClient0 = serverUart0->accept();
    if (newClient0) {
        if (clientUart0 && clientUart0.connected()) clientUart0.stop();
        clientUart0 = newClient0;
    }

    if (clientUart0) {
        if (clientUart0.connected()) {
            int tcpBytes = clientUart0.available();
            if (tcpBytes > 0) {
                int readBytes = clientUart0.read(ioBuffer, min((size_t)tcpBytes, sizeof(ioBuffer)));
                if (readBytes > 0) Serial1.write(ioBuffer, readBytes);
            }

            int uartBytes = Serial1.available();
            if (uartBytes > 0) {
                int readBytes = Serial1.readBytes((char*)ioBuffer, min((size_t)uartBytes, sizeof(ioBuffer)));
                if (readBytes > 0) clientUart0.write(ioBuffer, readBytes);
            }
        } else {
            clientUart0.stop();
        }
    }

    // -------------------------------------------------------------
    // Bridge 2: UART1 (Serial2)
    // -------------------------------------------------------------
    EthernetClient newClient1 = serverUart1->accept();
    if (newClient1) {
        if (clientUart1 && clientUart1.connected()) clientUart1.stop();
        clientUart1 = newClient1;
    }

    if (clientUart1) {
        if (clientUart1.connected()) {
            int tcpBytes = clientUart1.available();
            if (tcpBytes > 0) {
                int readBytes = clientUart1.read(ioBuffer, min((size_t)tcpBytes, sizeof(ioBuffer)));
                if (readBytes > 0) Serial2.write(ioBuffer, readBytes);
            }

            int uartBytes = Serial2.available();
            if (uartBytes > 0) {
                int readBytes = Serial2.readBytes((char*)ioBuffer, min((size_t)uartBytes, sizeof(ioBuffer)));
                if (readBytes > 0) clientUart1.write(ioBuffer, readBytes);
            }
        } else {
            clientUart1.stop();
        }
    }

    // -------------------------------------------------------------
    // GPIO Remote Control TCP Socket
    // -------------------------------------------------------------
    EthernetClient newControlClient = serverControl->accept();
    if (newControlClient) {
        if (clientControl && clientControl.connected()) clientControl.stop();
        clientControl = newControlClient;
    }

    if (clientControl) {
        if (clientControl.connected()) {
            if (clientControl.available()) {
                String cmd = clientControl.readStringUntil('\n');
                cmd.trim();

                if (cmd == "SET OUT1 0") {
                    digitalWrite(PIN_OUT1, LOW);
                    clientControl.println("OK: OUT1=0");
                } else if (cmd == "SET OUT1 1") {
                    digitalWrite(PIN_OUT1, HIGH);
                    clientControl.println("OK: OUT1=1");
                } else if (cmd == "SET OUT2 0") {
                    digitalWrite(PIN_OUT2, LOW);
                    clientControl.println("OK: OUT2=0");
                } else if (cmd == "SET OUT2 1") {
                    digitalWrite(PIN_OUT2, HIGH);
                    clientControl.println("OK: OUT2=1");
                } else if (cmd == "READ IN1") {
                    clientControl.println(digitalRead(PIN_IN1) == HIGH ? "1" : "0");
                } else if (cmd == "READ IN2") {
                    clientControl.println(digitalRead(PIN_IN2) == HIGH ? "1" : "0");
                } else if (cmd == "STATUS") {
                    clientControl.print("IN1: ");
                    clientControl.print(digitalRead(PIN_IN1));
                    clientControl.print(" | IN2: ");
                    clientControl.print(digitalRead(PIN_IN2));
                    clientControl.print(" | OUT1: ");
                    clientControl.print(digitalRead(PIN_OUT1));
                    clientControl.print(" | OUT2: ");
                    clientControl.println(digitalRead(PIN_OUT2));
                } else if (cmd.length() > 0) {
                    clientControl.println("ERR: UNKNOWN_CMD");
                }
            }
        } else {
            clientControl.stop();
        }
    }
}