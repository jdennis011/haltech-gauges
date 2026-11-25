// Bench rig for the hub's FG Falcon vehicle CAN (docs/steering-wheel.md, "Bench
// rig"): a bare ESP32-C3 and an SN65HVD230 breakout on the hub's vehicle CAN
// port, standing in for the Nexus Rebel's CAN 2. It prints every frame it hears,
// and on each change exactly which bits went on or off, so a cruise button
// pressed on the wheel shows up as "+b2.2". It can also keep quiet (listen
// only), send a frame by hand, or play the FG PCM's own cruise frames, with the
// cruise signals set from a web page, so the hub's Listen only capture has
// something to show.
//
// Wiring (3.3 V transceiver):  C3 3V3 -> 3V3, GND -> GND,
//   GPIO 4 -> CTX (CAN TX), GPIO 5 -> CRX (CAN RX), CANH/CANL -> the hub's
//   vehicle CAN port. Two-node bus: 120 R at each end (the breakout has one).
//
// Web page: the rig is a Wi-Fi access point "fgtest" (password "fgtestcan");
// http://192.168.4.1 has the PCM cruise signals as controls, the console and
// the table of ids heard.
//
// Serial console, 115200, on the USB port (and UART0):
//   h            this list
//   t            table: every id heard, count, period, last data
//   s 500        speed in kbit/s: 125, 250, 500, 1000 (restarts the port)
//   l            listen only on/off (no ACK, nothing sent)
//   k            transceiver self test (no other node needed)
//   p            play FG PCM cruise frames 0x12D/0x425/0x427 at 10 Hz on/off
//   v            the PCM cruise signals and the bytes they make
//   v speed 110  set one: status 0-7, enable 0/1, set 0/1, speed km/h, ind 0/1
//   x 437 00 00 04 00 00 00 00 00   send one frame (id in hex, then data bytes)
//   x 1FFFFFFF 01                   a 29-bit id is any id over 0x7FF
//   c            counts and TEC/REC, bus state
//   r            forget the table and the change baselines
//   q            quiet: change lines on/off (the table still fills)

#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <driver/twai.h>
#include <driver/gpio.h>
#include <string.h>

namespace {

constexpr gpio_num_t kTxPin = GPIO_NUM_4;
constexpr gpio_num_t kRxPin = GPIO_NUM_5;
constexpr size_t kMaxIds = 64;
constexpr char kApSsid[] = "fgtest";
constexpr char kApPass[] = "fgtestcan";

struct Seen {
    bool used = false;
    uint32_t id = 0;
    bool extended = false;
    uint8_t len = 0;
    uint8_t data[8] = {};
    uint32_t count = 0;
    uint32_t lastMs = 0;
    uint32_t periodMs = 0;  // smoothed
};
Seen table[kMaxIds];

uint16_t kbps = 500;
bool listenOnly = false;
bool playing = false;
bool quiet = false;
bool portUp = false;
uint32_t rxCount = 0, txCount = 0, txFail = 0;

// The PCM's cruise signals, as the web page and the v command set them, laid
// out per jakka351's FG_Falcon_HighSpeed_CAN.dbc (big-endian bit numbering):
//   0x12D Cruise_Status     53|3   byte 6 bits 5..3   0 off, 1 on, 2 resume, 7 active
//   0x425 Cruise_Enable      0|1   byte 0 bit 0
//   0x425 Cruise_Set         1|1   byte 0 bit 1
//   0x425 Cruise_Set_Speed  15|16  bytes 1-2, high byte first, km/h
//   0x427 Cruise_Set_Ind    46|1   byte 5 bit 6
// Starts as cruise on and set at 100 km/h, so the hub's capture lists something.
struct Pcm {
    uint8_t status = 1;
    bool enable = true;
    bool set = true;
    uint16_t speed = 100;
    bool ind = true;
} pcm;

// Everything printed also lands in a ring the web page reads from.
constexpr size_t kLogSize = 6144;
char logRing[kLogSize];
uint32_t logTotal = 0;

WebServer server(80);

// Everything goes to both the USB port and UART0, whichever the cable is on.
void out(const char* s) {
    Serial.print(s);
#if ARDUINO_USB_CDC_ON_BOOT
    Serial0.print(s);
#endif
    for (; *s; s++) logRing[logTotal++ % kLogSize] = *s;
}
void outf(const char* fmt, ...) {
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    out(buf);
}

twai_timing_config_t timingFor(uint16_t k) {
    switch (k) {
        case 125: return TWAI_TIMING_CONFIG_125KBITS();
        case 250: return TWAI_TIMING_CONFIG_250KBITS();
        case 1000: return TWAI_TIMING_CONFIG_1MBITS();
        default: return TWAI_TIMING_CONFIG_500KBITS();
    }
}

void stopPort() {
    if (!portUp) return;
    twai_stop();
    twai_driver_uninstall();
    portUp = false;
}

bool startPort() {
    stopPort();
    twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT(kTxPin, kRxPin, listenOnly ? TWAI_MODE_LISTEN_ONLY : TWAI_MODE_NORMAL);
    g.rx_queue_len = 32;
    g.tx_queue_len = 8;
    twai_timing_config_t t = timingFor(kbps);
    twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
    if (twai_driver_install(&g, &t, &f) != ESP_OK) {
        out("twai: driver install failed\n");
        return false;
    }
    if (twai_start() != ESP_OK) {
        out("twai: start failed\n");
        twai_driver_uninstall();
        return false;
    }
    portUp = true;
    outf("port up: %u kbit/s, %s, TX GPIO %d, RX GPIO %d\n", kbps, listenOnly ? "listen only" : "normal", int(kTxPin), int(kRxPin));
    return true;
}

const char* busState() {
    twai_status_info_t st = {};
    if (!portUp || twai_get_status_info(&st) != ESP_OK) return "down";
    return st.state == TWAI_STATE_RUNNING ? "running" : st.state == TWAI_STATE_BUS_OFF ? "bus-off" : st.state == TWAI_STATE_RECOVERING ? "recovering" : "stopped";
}

Seen* slot(uint32_t id, bool extended) {
    for (size_t i = 0; i < kMaxIds; i++)
        if (table[i].used && table[i].id == id && table[i].extended == extended) return &table[i];
    for (size_t i = 0; i < kMaxIds; i++)
        if (!table[i].used) {
            table[i] = Seen();
            table[i].used = true;
            table[i].id = id;
            table[i].extended = extended;
            return &table[i];
        }
    return nullptr;
}

void hex(char* buf, size_t n, const uint8_t* d, uint8_t len) {
    size_t at = 0;
    for (uint8_t i = 0; i < len && at + 3 < n; i++) at += snprintf(buf + at, n - at, "%02X ", d[i]);
    if (at && buf[at - 1] == ' ') buf[at - 1] = 0;
}

void onFrame(const twai_message_t& m) {
    rxCount++;
    const uint32_t now = millis();
    Seen* s = slot(m.identifier, m.extd);
    if (!s) return;
    const bool first = s->count == 0;
    const uint32_t gap = first ? 0 : now - s->lastMs;
    s->periodMs = first ? 0 : (s->periodMs ? (s->periodMs * 7 + gap) / 8 : gap);
    s->lastMs = now;
    s->count++;
    const uint8_t len = m.data_length_code > 8 ? 8 : m.data_length_code;
    const bool changed = first || len != s->len || memcmp(s->data, m.data, len) != 0;
    if (changed && !quiet) {
        char d[32], diff[96];
        hex(d, sizeof(d), m.data, len);
        size_t at = 0;
        if (!first) {
            // Which bits came on (+) and went off (-), as byte.bit.
            for (uint8_t b = 0; b < len; b++) {
                const uint8_t was = b < s->len ? s->data[b] : 0;
                const uint8_t on = m.data[b] & ~was, off = was & ~m.data[b];
                for (int bit = 0; bit < 8; bit++) {
                    if ((on >> bit) & 1 && at < sizeof(diff) - 8) at += snprintf(diff + at, sizeof(diff) - at, "+b%u.%d ", b, bit);
                    if ((off >> bit) & 1 && at < sizeof(diff) - 8) at += snprintf(diff + at, sizeof(diff) - at, "-b%u.%d ", b, bit);
                }
            }
        }
        diff[at] = 0;
        outf("%8lu  %s%0*lX [%u] %-23s %s%s\n", (unsigned long)now, m.extd ? "x" : " ", m.extd ? 8 : 3,
             (unsigned long)m.identifier, len, d, first ? "new" : "", diff);
    }
    s->len = len;
    memcpy(s->data, m.data, len);
}

bool send(uint32_t id, bool extended, const uint8_t* data, uint8_t len) {
    if (!portUp || listenOnly) {
        out("not sending: port down or listen only\n");
        return false;
    }
    twai_message_t m = {};
    m.identifier = id;
    m.extd = extended;
    m.data_length_code = len;
    memcpy(m.data, data, len);
    if (twai_transmit(&m, pdMS_TO_TICKS(20)) == ESP_OK) {
        txCount++;
        return true;
    }
    txFail++;
    return false;
}

// The three PCM frames from the signals above; every other signal in them is 0.
void pcmFrames(uint8_t f12d[8], uint8_t f425[8], uint8_t f427[8]) {
    memset(f12d, 0, 8);
    memset(f425, 0, 8);
    memset(f427, 0, 8);
    f12d[6] = uint8_t((pcm.status & 7) << 3);
    f425[0] = uint8_t((pcm.enable ? 1 : 0) | (pcm.set ? 2 : 0));
    f425[1] = uint8_t(pcm.speed >> 8);
    f425[2] = uint8_t(pcm.speed & 0xFF);
    f427[5] = pcm.ind ? uint8_t(1 << 6) : 0;
}

void sendPcm() {
    uint8_t a[8], b[8], c[8];
    pcmFrames(a, b, c);
    send(0x12D, false, a, 8);
    send(0x425, false, b, 8);
    send(0x427, false, c, 8);
}

void playPcm() {
    static uint32_t lastMs = 0;
    const uint32_t now = millis();
    if (now - lastMs < 100) return;
    lastMs = now;
    sendPcm();
}

// One signal by name, from the v command or the web page. False for an unknown name.
bool setSignal(const char* key, const char* value) {
    const long v = strtol(value, nullptr, 10);
    if (!strcmp(key, "status")) pcm.status = uint8_t(v & 7);
    else if (!strcmp(key, "enable")) pcm.enable = v != 0;
    else if (!strcmp(key, "set")) pcm.set = v != 0;
    else if (!strcmp(key, "speed")) pcm.speed = uint16_t(v < 0 ? 0 : v > 65535 ? 65535 : v);
    else if (!strcmp(key, "ind")) pcm.ind = v != 0;
    else return false;
    return true;
}

void printSignals() {
    uint8_t a[8], b[8], c[8];
    pcmFrames(a, b, c);
    char ha[32], hb[32], hc[32];
    hex(ha, sizeof(ha), a, 8);
    hex(hb, sizeof(hb), b, 8);
    hex(hc, sizeof(hc), c, 8);
    outf("Cruise_Status %u  Cruise_Enable %u  Cruise_Set %u  Cruise_Set_Speed %u km/h  Cruise_Set_Ind %u\n"
         "  12D %s\n  425 %s\n  427 %s\n",
         pcm.status, pcm.enable, pcm.set, pcm.speed, pcm.ind, ha, hb, hc);
}

void printTable() {
    out("      id  len  count   period  data\n");
    size_t n = 0;
    for (size_t i = 0; i < kMaxIds; i++) {
        const Seen& s = table[i];
        if (!s.used) continue;
        n++;
        char d[32];
        hex(d, sizeof(d), s.data, s.len);
        outf("%s%0*lX   %u  %6lu  %5lu ms  %s\n", s.extended ? "x" : " ", s.extended ? 8 : 3, (unsigned long)s.id, s.len,
             (unsigned long)s.count, (unsigned long)s.periodMs, d);
    }
    if (!n) out("nothing heard yet\n");
}

// Is the transceiver there and wired right? In NO_ACK mode the controller needs
// no other node to acknowledge, but it still has to see its own bits come back
// on RX, which only a powered transceiver (or a TX-RX jumper) gives it. So a
// frame that goes out and is received back is the transceiver saying hello; a
// frame that fails means TX never reached RX: power, GND, CTX/CRX swapped, or
// the RS pin high (standby) on the breakout.
void selfTest() {
    const bool wasListen = listenOnly;
    stopPort();
    // First the quiet bus: a powered transceiver holds CRX high (recessive). Read
    // RX with a pull-down on, so a floating pin reads 0 and only a driven pin 1.
    gpio_reset_pin(kRxPin);
    gpio_set_direction(kRxPin, GPIO_MODE_INPUT);
    gpio_set_pull_mode(kRxPin, GPIO_PULLDOWN_ONLY);
    delay(2);
    const int rxIdle = gpio_get_level(kRxPin);
    gpio_set_pull_mode(kRxPin, GPIO_FLOATING);
    outf("self test: RX (GPIO %d) idle level %d, %s\n", int(kRxPin), rxIdle,
         rxIdle ? "something drives it high: transceiver powered and CRX wired" : "nothing drives it: no 3V3 to the breakout, or CRX not on this pin");
    twai_general_config_t g = TWAI_GENERAL_CONFIG_DEFAULT(kTxPin, kRxPin, TWAI_MODE_NO_ACK);
    g.alerts_enabled = TWAI_ALERT_TX_SUCCESS | TWAI_ALERT_TX_FAILED | TWAI_ALERT_BUS_ERROR | TWAI_ALERT_BUS_OFF;
    twai_timing_config_t t = timingFor(kbps);
    twai_filter_config_t f = TWAI_FILTER_CONFIG_ACCEPT_ALL();
    if (twai_driver_install(&g, &t, &f) != ESP_OK || twai_start() != ESP_OK) {
        out("self test: driver would not start\n");
    } else {
        twai_message_t m = {};
        m.identifier = 0x7FF;
        m.self = 1;
        m.data_length_code = 8;
        for (int i = 0; i < 8; i++) m.data[i] = 0x55 ^ i;
        const bool queued = twai_transmit(&m, pdMS_TO_TICKS(50)) == ESP_OK;
        uint32_t alerts = 0;
        twai_read_alerts(&alerts, pdMS_TO_TICKS(200));
        twai_message_t back = {};
        const bool echoed = twai_receive(&back, pdMS_TO_TICKS(50)) == ESP_OK && back.identifier == 0x7FF && back.data[0] == 0x55;
        twai_status_info_t st = {};
        twai_get_status_info(&st);
        if (queued && (alerts & TWAI_ALERT_TX_SUCCESS) && echoed)
            out("self test: PASS, the transceiver echoes TX back on RX\n");
        else
            outf("self test: FAIL (queued %d, tx ok %d, echoed %d, bus errors %lu, TEC %lu). TX never came back on RX:\n"
                 "  check 3V3 and GND to the breakout, GPIO %d -> CTX, GPIO %d -> CRX, and that RS is low\n",
                 queued, !!(alerts & TWAI_ALERT_TX_SUCCESS), echoed, (unsigned long)st.bus_error_count, (unsigned long)st.tx_error_counter,
                 int(kTxPin), int(kRxPin));
        twai_stop();
        twai_driver_uninstall();
    }
    listenOnly = wasListen;
    startPort();
}

void printCounts() {
    twai_status_info_t st = {};
    const bool ok = portUp && twai_get_status_info(&st) == ESP_OK;
    outf("rx %lu  tx %lu  tx failed %lu  | %s  TEC %lu  REC %lu  rx missed %lu  bus errors %lu  | %u kbit/s%s%s\n",
         (unsigned long)rxCount, (unsigned long)txCount, (unsigned long)txFail, busState(), ok ? (unsigned long)st.tx_error_counter : 0,
         ok ? (unsigned long)st.rx_error_counter : 0, ok ? (unsigned long)st.rx_missed_count : 0, ok ? (unsigned long)st.bus_error_count : 0,
         kbps, listenOnly ? ", listen only" : "", playing ? ", playing PCM frames" : "");
}

void help() {
    out("fgtest: the hub's vehicle CAN seen from the Rebel's seat\n"
        "  h  this list        t  table of ids heard      c  counts and bus state\n"
        "  s <kbps>  125/250/500/1000     l  listen only on/off    q  quiet on/off\n"
        "  p  play FG PCM cruise frames 0x12D/0x425/0x427 on/off\n"
        "  v  the PCM cruise signals;  v <status|enable|set|speed|ind> <value>  sets one\n"
        "  x <id hex> <bytes hex...>  send one frame      r  forget the table\n"
        "  k  transceiver self test (no other node needed)\n");
}

void command(char* line) {
    while (*line == ' ') line++;
    const char c = line[0];
    char* arg = line + 1;
    while (*arg == ' ') arg++;
    switch (c) {
        case 0: break;
        case 'h': case '?': help(); break;
        case 't': printTable(); break;
        case 'c': printCounts(); break;
        case 'r': for (auto& s : table) s.used = false; rxCount = txCount = txFail = 0; out("table cleared\n"); break;
        case 'q': quiet = !quiet; outf("change lines %s\n", quiet ? "off" : "on"); break;
        case 'l': listenOnly = !listenOnly; startPort(); break;
        case 'k': selfTest(); break;
        case 'p': playing = !playing; outf("PCM frames %s\n", playing ? "playing at 10 Hz" : "stopped"); break;
        case 'v': {
            if (!*arg) { printSignals(); break; }
            char* sp = strchr(arg, ' ');
            if (sp) *sp = 0;
            if (!sp || !setSignal(arg, sp + 1)) { out("v <status|enable|set|speed|ind> <value>\n"); break; }
            printSignals();
            break;
        }
        case 's': {
            const int k = atoi(arg);
            if (k != 125 && k != 250 && k != 500 && k != 1000) { out("speed is 125, 250, 500 or 1000\n"); break; }
            kbps = uint16_t(k);
            startPort();
            break;
        }
        case 'x': {
            char* end;
            const uint32_t id = strtoul(arg, &end, 16);
            if (end == arg) { out("x <id hex> <bytes hex...>\n"); break; }
            uint8_t data[8];
            uint8_t len = 0;
            for (char* p = end; len < 8;) {
                while (*p == ' ') p++;
                if (!*p) break;
                char* e2;
                data[len] = uint8_t(strtoul(p, &e2, 16));
                if (e2 == p) break;
                len++;
                p = e2;
            }
            const bool ext = id > 0x7FF;
            outf("send %s%lX [%u]: %s\n", ext ? "x" : "", (unsigned long)id, len, send(id, ext, data, len) ? "ok" : "failed (no ACK? bus down?)");
            break;
        }
        default: outf("unknown '%c'; h for help\n", c); break;
    }
}

void pollConsole(Stream& in) {
    static char line[96];
    static size_t at = 0;
    while (in.available()) {
        const char ch = char(in.read());
        if (ch == '\r' || ch == '\n') {
            line[at] = 0;
            at = 0;
            command(line);
        } else if (at < sizeof(line) - 1 && ch >= ' ') {
            line[at++] = ch;
        }
    }
}

// ---- web page -------------------------------------------------------------

const char kPage[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>fgtest</title>
<style>
body{font:14px system-ui,sans-serif;background:#111;color:#ddd;margin:0;padding:12px;max-width:900px}
h1{font-size:16px;margin:0 0 8px}
section{background:#1b1b1b;border:1px solid #333;border-radius:8px;padding:10px;margin-bottom:10px}
section b{display:block;margin-bottom:6px}
button{background:#2a2a2a;color:#eee;border:1px solid #555;border-radius:6px;padding:6px 10px;margin:2px;cursor:pointer}
button.on{background:#2d6a2d;border-color:#4c4}
input,select{background:#222;color:#eee;border:1px solid #555;border-radius:6px;padding:5px;margin:2px}
pre{background:#000;color:#9f9;padding:8px;height:260px;overflow:auto;margin:6px 0 0;font:12px/1.4 ui-monospace,monospace;white-space:pre-wrap}
table{border-collapse:collapse;font:12px ui-monospace,monospace}
td,th{padding:2px 8px;text-align:left;border-bottom:1px solid #333}
label{margin-right:10px;white-space:nowrap}
.row{display:flex;flex-wrap:wrap;gap:6px;align-items:center}
.mono{font:12px ui-monospace,monospace;color:#aaa;margin-top:6px}
</style></head><body>
<h1>fgtest: the FG PCM's cruise frames on the hub's vehicle CAN</h1>
<section><b>PCM cruise signals (0x12D, 0x425, 0x427)</b>
<div class="row">
<label>Cruise_Status <select id="status"><option value="0">0 Off</option><option value="1">1 On</option><option value="2">2 Resume</option><option value="7">7 Active</option></select></label>
<label><input type="checkbox" id="enable"> Cruise_Enable</label>
<label><input type="checkbox" id="set"> Cruise_Set</label>
<label>Cruise_Set_Speed <input type="number" id="speed" min="0" max="65535" style="width:70px"> km/h</label>
<label><input type="checkbox" id="ind"> Cruise_Set_Ind</label>
</div>
<div class="row"><button id="play">Play at 10 Hz</button><button onclick="pcm('once=1')">Send once</button></div>
<div class="mono" id="bytes"></div>
<div class="mono" id="bus"></div>
</section>
<section><b>Console</b>
<div class="row">
<button onclick="cmd('t')">t table</button><button onclick="cmd('c')">c counts</button><button onclick="cmd('r')">r clear</button>
<button onclick="cmd('q')">q quiet</button><button onclick="cmd('l')">l listen only</button><button onclick="cmd('k')">k self test</button>
<button onclick="cmd('v')">v signals</button><button onclick="cmd('h')">h help</button>
<input id="line" placeholder="x 437 00 00 04 00 00 00 00 00" size="34"><button onclick="cmd(line.value)">send</button>
</div>
<pre id="log"></pre>
</section>
<section><b>Heard</b><table id="heard"></table></section>
<script>
const $=id=>document.getElementById(id);
let next=0,playing=false;
function showControls(s){$('status').value=s.status;$('enable').checked=!!s.enable;$('set').checked=!!s.set;$('speed').value=s.speed;$('ind').checked=!!s.ind;}
function showStatus(s){playing=!!s.play;$('play').textContent=playing?'Playing at 10 Hz (stop)':'Play at 10 Hz';$('play').className=playing?'on':'';
$('bytes').textContent='12D '+s.f12d+'    425 '+s.f425+'    427 '+s.f427;
$('bus').textContent=s.kbps+' kbit/s, '+s.bus+(s.listen?', listen only':'')+'    rx '+s.rx+'  tx '+s.tx+'  tx failed '+s.txfail;}
function pcm(extra){const q='status='+$('status').value+'&enable='+(+$('enable').checked)+'&set='+(+$('set').checked)+'&speed='+($('speed').value||0)+'&ind='+(+$('ind').checked)+(extra?'&'+extra:'');
fetch('/pcm?'+q).then(r=>r.json()).then(s=>{showControls(s);showStatus(s);});}
for(const id of ['status','enable','set','speed','ind'])$(id).addEventListener('change',()=>pcm(''));
$('play').onclick=()=>pcm('play='+(playing?0:1));
function cmd(s){if(!s)return;fetch('/cmd',{method:'POST',body:s});$('line').value='';}
$('line').addEventListener('keydown',e=>{if(e.key==='Enter')cmd($('line').value);});
async function pollLog(){try{const r=await fetch('/log?since='+next);const t=await r.text();next=+r.headers.get('X-Next');
if(t){const p=$('log');const stick=p.scrollTop+p.clientHeight>=p.scrollHeight-6;p.textContent+=t;if(p.textContent.length>30000)p.textContent=p.textContent.slice(-20000);if(stick)p.scrollTop=p.scrollHeight;}}catch(e){}setTimeout(pollLog,400);}
async function pollTable(){try{const rows=await(await fetch('/table')).json();
$('heard').innerHTML='<tr><th>id</th><th>len</th><th>count</th><th>period</th><th>age</th><th>data</th></tr>'+(rows.length?rows.map(r=>'<tr><td>'+r.id+'</td><td>'+r.len+'</td><td>'+r.count+'</td><td>'+r.period+' ms</td><td>'+r.age+' ms</td><td>'+r.data+'</td></tr>').join(''):'<tr><td colspan="6">nothing heard yet</td></tr>');
showStatus(await(await fetch('/state')).json());}catch(e){}setTimeout(pollTable,700);}
fetch('/state').then(r=>r.json()).then(s=>{showControls(s);showStatus(s);});
pollLog();pollTable();
</script></body></html>)HTML";

String stateJson() {
    uint8_t a[8], b[8], c[8];
    pcmFrames(a, b, c);
    char ha[32], hb[32], hc[32];
    hex(ha, sizeof(ha), a, 8);
    hex(hb, sizeof(hb), b, 8);
    hex(hc, sizeof(hc), c, 8);
    char buf[320];
    snprintf(buf, sizeof(buf),
             "{\"status\":%u,\"enable\":%d,\"set\":%d,\"speed\":%u,\"ind\":%d,\"play\":%d,\"listen\":%d,\"kbps\":%u,"
             "\"f12d\":\"%s\",\"f425\":\"%s\",\"f427\":\"%s\",\"rx\":%lu,\"tx\":%lu,\"txfail\":%lu,\"bus\":\"%s\"}",
             pcm.status, pcm.enable, pcm.set, pcm.speed, pcm.ind, playing, listenOnly, kbps, ha, hb, hc,
             (unsigned long)rxCount, (unsigned long)txCount, (unsigned long)txFail, busState());
    return String(buf);
}

void handleCmd() {
    char line[96];
    strlcpy(line, server.arg("plain").c_str(), sizeof(line));
    outf("> %s\n", line);
    command(line);
    server.send(200, "text/plain", "ok");
}

// The log since a byte offset the page remembers; X-Next is the offset to ask
// for next time. An offset older than the ring, or from before a reboot, gets
// everything the ring still has.
void handleLog() {
    uint32_t since = server.hasArg("since") ? strtoul(server.arg("since").c_str(), nullptr, 10) : 0;
    const uint32_t oldest = logTotal > kLogSize ? logTotal - kLogSize : 0;
    if (since < oldest || since > logTotal) since = oldest;
    String s;
    s.reserve(logTotal - since);
    for (uint32_t i = since; i < logTotal; i++) s += logRing[i % kLogSize];
    server.sendHeader("X-Next", String(logTotal));
    server.send(200, "text/plain; charset=utf-8", s);
}

void handleTable() {
    const uint32_t now = millis();
    String s = "[";
    for (size_t i = 0; i < kMaxIds; i++) {
        const Seen& t = table[i];
        if (!t.used) continue;
        char d[32], row[128];
        hex(d, sizeof(d), t.data, t.len);
        snprintf(row, sizeof(row), "%s{\"id\":\"%s%0*lX\",\"len\":%u,\"count\":%lu,\"period\":%lu,\"age\":%lu,\"data\":\"%s\"}",
                 s.length() > 1 ? "," : "", t.extended ? "x" : "", t.extended ? 8 : 3, (unsigned long)t.id, t.len,
                 (unsigned long)t.count, (unsigned long)t.periodMs, (unsigned long)(now - t.lastMs), d);
        s += row;
    }
    s += "]";
    server.send(200, "application/json", s);
}

// /pcm?status=7&enable=1&set=1&speed=100&ind=1[&play=1|0][&once=1]: any subset.
void handlePcm() {
    static const char* const keys[] = {"status", "enable", "set", "speed", "ind"};
    for (const char* k : keys)
        if (server.hasArg(k)) setSignal(k, server.arg(k).c_str());
    if (server.hasArg("play")) {
        const bool want = server.arg("play") == "1";
        if (want != playing) {
            playing = want;
            outf("PCM frames %s\n", playing ? "playing at 10 Hz" : "stopped");
        }
    }
    if (server.hasArg("once")) sendPcm();
    server.send(200, "application/json", stateJson());
}

void startWeb() {
    WiFi.mode(WIFI_AP);
    // The Lolin C3 Mini's antenna mismatch drops the link at full power.
    WiFi.setTxPower(WIFI_POWER_8_5dBm);
    WiFi.softAP(kApSsid, kApPass);
    server.on("/", HTTP_GET, []() { server.send_P(200, "text/html; charset=utf-8", kPage); });
    server.on("/cmd", HTTP_POST, handleCmd);
    server.on("/log", HTTP_GET, handleLog);
    server.on("/table", HTTP_GET, handleTable);
    server.on("/state", HTTP_GET, []() { server.send(200, "application/json", stateJson()); });
    server.on("/pcm", HTTP_GET, handlePcm);
    server.onNotFound([]() { server.send(404, "text/plain", "fgtest: not here"); });
    server.begin();
    outf("web ui: http://%s on Wi-Fi \"%s\", password \"%s\"\n", WiFi.softAPIP().toString().c_str(), kApSsid, kApPass);
}

}  // namespace

void setup() {
    Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
    Serial0.begin(115200);
#endif
    delay(600);
    out("\nfgtest: ESP32-C3 + SN65HVD230 on the hub's vehicle CAN\n");
    help();
    startWeb();
    startPort();
}

void loop() {
    twai_message_t m;
    while (portUp && twai_receive(&m, 0) == ESP_OK) onFrame(m);
    if (playing) playPcm();
    pollConsole(Serial);
#if ARDUINO_USB_CDC_ON_BOOT
    pollConsole(Serial0);
#endif
    server.handleClient();
    // Bus-off (nobody acknowledging, or wrong speed): try to come back.
    static uint32_t lastCheck = 0;
    const uint32_t now = millis();
    if (portUp && now - lastCheck > 500) {
        lastCheck = now;
        twai_status_info_t st;
        if (twai_get_status_info(&st) == ESP_OK && st.state == TWAI_STATE_BUS_OFF) {
            out("bus-off: recovering (speed right? other node up?)\n");
            twai_initiate_recovery();
        } else if (twai_get_status_info(&st) == ESP_OK && st.state == TWAI_STATE_STOPPED) {
            twai_start();
        }
    }
    delay(1);
}
