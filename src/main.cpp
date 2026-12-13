#include <Arduino.h>
#include <WiFiManager.h>
#include <esp_wifi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <FS.h>
#include <LittleFS.h>
#include <Wire.h>
#include <ESPmDNS.h>
#include "movement.h"
#include "runner.h"
#include "pen.h"
#include "display.h"
#include "controller.h"
#include "persist.h"
#include "logger.h"
#include "diagnostics.h"
#include "portalhtml.h"
#include <esp_attr.h>
#include <esp_system.h>

AsyncWebServer server(80);

Movement *movement;
Runner *runner;
Pen *pen;
Display *display;

Controller *controller;

void notFound(AsyncWebServerRequest *request)
{
    request->send(404, "text/plain", "Not found");
}

std::vector<const char *> menu = {"wifi", "custom", "sep"};

const char *HOTSPOT_SSID = "Mural";

// Set by the "use without WiFi" button, so the next boot hosts its own network instead of
// joining one. RTC memory holds garbage after a power-on, hence the magic value rather than
// a plain bool; the flag is cleared on the first boot that reads it.
const uint32_t HOTSPOT_BOOT_MAGIC = 0x4D555241; // "MURA"
RTC_NOINIT_ATTR uint32_t hotspotBootFlag;

// Set from a web request, acted on in loop() so the response can go out first.
volatile bool restartRequested = false;

void setup()
{
    delay(10);
    Serial.begin(115200); // was 9600: logging blocks the loop ~1 ms per character at that speed
    Log.printf("\nMural firmware %s (built %s %s)\n", MURAL_FW_VERSION, __DATE__, __TIME__);

    // First thing: record why we (re)booted - brownouts show up here.
    persist.begin();

    if (!LittleFS.begin(true)) {
        Log.println("An Error has occurred while mounting LittleFS");
        return;
    }

    display = new Display();
    Log.println("Initialized display");

    // initialize movement right away or the motors can start creeping due to floating output
    movement = new Movement(display);
    Log.println("Initialized steppers");

    // Consume the flag, so a restart for any other reason goes back to the normal WiFi flow.
    // Both entry points restart with ESP.restart(); the reset-reason check also prevents
    // uninitialised RTC memory from requesting hotspot mode after a cold boot.
    bool hotspotMode = esp_reset_reason() == ESP_RST_SW && hotspotBootFlag == HOTSPOT_BOOT_MAGIC;
    hotspotBootFlag = 0;
    String ipAddress;

    bool resetAfterConnect = false;
    if (hotspotMode) {
        // No WiFi at all: host our own network and serve the UI on it.
        Log.println("Starting hotspot mode (no WiFi)");
        // The station path gets its country from WiFiManager; an AP needs it applied here.
        String wifiCountry = persist.loadWifiCountry();
        WiFi.mode(WIFI_AP);
        esp_wifi_set_country_code(wifiCountry.length() > 0 ? wifiCountry.c_str() : "US", true);
        if (!WiFi.softAP(HOTSPOT_SSID)) {
            Log.println("Hotspot failed to start");
        }
        ipAddress = WiFi.softAPIP().toString();
        char country[3] = {'?', '?', '\0'};
        wifi_country_t appliedCountry;
        if (esp_wifi_get_country(&appliedCountry) == ESP_OK) {
            country[0] = appliedCountry.cc[0];
            country[1] = appliedCountry.cc[1];
        }
        Log.printf("Hotspot \"%s\" ready at http://%s, country %s\n", HOTSPOT_SSID, ipAddress.c_str(), country);
        Log.println("Power cycle to go back to normal WiFi mode");
    } else {
        // No 802.11n (HT) on this installation. On HT rates the ESP32 could not complete the
        // WPA2 handshake once the signal dropped to about -66 dBm (nikivanov/mural#109), and
        // behind the mesh AP it stayed associated while all inbound traffic stopped - no TCP on
        // any port, no ICMP, while its own ARP replies still went out. OFDM without HT (11bg)
        // associates and stays reliable here; 11b-only also avoids HT, but its 1-11 Mbit rates
        // are slower and use far more airtime. There is nothing to gain from HT: this serves a
        // few tens of KB of web UI.
        WiFi.mode(WIFI_STA);
        if (esp_wifi_set_protocol(WIFI_IF_STA, WIFI_PROTOCOL_11B | WIFI_PROTOCOL_11G) != ESP_OK) {
            Log.println("Could not disable 802.11n (HT) - WiFi may be less reliable");
        }

        // The radio is allowed to sleep by default, which costs 200-400 ms on every response
        // (and on every command during a drawing) while the modem wakes for the AP's beacon.
        // Mural runs off a mains supply, so there is nothing to save: keep the radio awake.
        WiFi.setSleep(false);

        WiFiManager wifiManager;

        std::function<void()> serverCallback = [&] () {
            resetAfterConnect = true;
            // Lets the user skip WiFi setup and run Mural off its own hotspot after a restart
            wifiManager.server->on("/offline", HTTP_POST, [&] () {
                hotspotBootFlag = HOTSPOT_BOOT_MAGIC;
                wifiManager.server->send(200, "text/html", OFFLINE_PAGE_HTML);
                wifiManager.stopConfigPortal();
            });
        };

        // The country code decides which channels and power levels the radio may use, so it
        // has to match where Mural is installed. It is asked for on the captive portal (empty
        // on the first boot, prefilled afterwards), kept in NVS and applied on every boot.
        // "US" is used until someone answers.
        String wifiCountry = persist.loadWifiCountry();
        // Length 3 preserves overlong input for rejection below; the pattern enforces two letters.
        WiFiManagerParameter countryParam("country", "WiFi country code (two letters, e.g. US)",
                                          wifiCountry.c_str(), 3,
                                          "size=2 pattern='[A-Za-z]{2}' title='Two letters, e.g. US'");
        wifiManager.addParameter(&countryParam);
        wifiManager.setSaveParamsCallback([&]() {
            String cc = countryParam.getValue();
            cc.trim();
            cc.toUpperCase();
            if (cc.length() == 2 && cc[0] >= 'A' && cc[0] <= 'Z' && cc[1] >= 'A' && cc[1] <= 'Z') {
                persist.saveWifiCountry(cc);
            } else {
                Log.println("Country code not saved - it must be two letters, e.g. US");
            }
        });

        wifiManager.setCountry(wifiCountry.length() > 0 ? wifiCountry : String("US"));
        wifiManager.setConnectTimeout(20);
        wifiManager.setConnectRetries(2);
        wifiManager.setCleanConnect(true);
        wifiManager.setTitle("Connect to WiFi");
        wifiManager.setMenu(menu);
        wifiManager.setCustomMenuHTML(OFFLINE_MENU_HTML);
        wifiManager.setWebServerCallback(serverCallback);
        wifiManager.autoConnect(HOTSPOT_SSID);

        if (resetAfterConnect) {
            Log.println(hotspotBootFlag == HOTSPOT_BOOT_MAGIC
                ? "Hotspot mode chosen in the captive portal, restarting..."
                : "Connected to WiFi through captive portal, restarting...");
            ESP.restart();
        }

        Log.println("Connected to wifi");

        wifi_country_t appliedCountry;
        if (esp_wifi_get_country(&appliedCountry) == ESP_OK) {
            Log.printf("WiFi country: %c%c, RSSI: %d dBm\n", appliedCountry.cc[0], appliedCountry.cc[1], WiFi.RSSI());
        }
        ipAddress = WiFi.localIP().toString();
    }

    MDNS.begin("mural");

    Log.println("Started mDNS for mural");

    pen = new Pen();
    Log.println("Initialized servo");

    runner = new Runner(movement, pen, display);
    Log.println("Initialized runner");

    controller = new Controller(movement, pen, runner, &server);
    controller->registerRoutes();
    registerDiagnosticsRoutes(&server, movement, pen, runner, controller, display);

    // Same switch as the captive portal button, reachable from the normal UI: useful when
    // Mural is taken somewhere without a usable WiFi network.
    server.on("/hotspot", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (runner->isRunning()) {
            request->send(409, "text/plain", "Not while drawing");
            return;
        }
        hotspotBootFlag = HOTSPOT_BOOT_MAGIC;
        request->send(200, "text/html", OFFLINE_PAGE_HTML);
        restartRequested = true;
    });

    // Registered last: handlers are tried in registration order, so the API routes above
    // answer first. With this first, every GET (/log, /diagnostics, /getState) made the
    // static handler look for a file that cannot exist and log an error before giving up.
    server.serveStatic("/", LittleFS, "/www/").setDefaultFile("index.html").setCacheControl("no-cache");

    server.onNotFound(notFound);

    Log.println("Finished setting up the server");

    server.begin();
    Log.println("Server started");

    display->displayHomeScreen("http://" + ipAddress, "or", "http://mural.local");
    
}

void loop()
{
    movement->runSteppers();
    // Right after stepping: between drawing increments the motors are momentarily
    // idle, which is when a consistent position can be saved.
    persist.loopPosition(movement, runner->isRunning());
    pen->update();
    runner->run();
    controller->loop();

    // Restart out here rather than in the handler, so its reply has gone out first.
    if (restartRequested) {
        restartRequested = false;
        delay(250);
        ESP.restart();
    }
}
