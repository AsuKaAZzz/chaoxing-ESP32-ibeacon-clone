/* iBeacon 广播复现固件（完整实现）
 *
 * 功能：在 ESP32 上复现一段 iBeacon 广播，参数可通过串口运行时修改并存入 NVS。
 *
 * 使用前必须填 "配置区" 的 5 个值 —— 全部来自你自己的抓包结果：
 *   BEACON_NAME  扫描器里显示的设备名（注意字符与字节的差异）
 *   UUID16       iBeacon UUID，16 字节
 *   ADV_MAC      广播地址，必须是静态随机地址（首字节 0xC0~0xFF）
 *   ADV_TICKS    广播间隔，单位 0.625 ms（扫描器显示 ms × 1.6）
 *   IBEACON_TX   报文内 TxPower，int8
 *
 * 平台：ESP32 / ESP32-S3 / ESP32-C3，Arduino-ESP32 2.x / 3.x
 * 串口：115200 8N1，指令需以 \r\n 结尾；USB CDC On Boot 必须 Enabled
 */

#include <Arduino.h>
#include <BLEDevice.h>
#include <esp_gap_ble_api.h>
#include <esp_bt.h>
#include <Preferences.h>
#include <esp_system.h>
#include <esp_random.h>
#include <ctype.h>

#define FW_VERSION "1.0"

/* ==================== 配置区（必填） ==================== */

// 设备名：长度受 SCAN_RSP 剩余空间限制（一般不超过 11 字节）
#define BEACON_NAME "BEACON"

// 16 字节 UUID
static const uint8_t UUID16[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
};

// 广播地址：首字节必须在 0xC0~0xFF
static uint8_t advMac[6] = {0xE0, 0x00, 0x00, 0x00, 0x00, 0x00};

// 广播间隔：0x0020 ~ 0x4000，单位 0.625 ms
#define ADV_TICKS 0x0320

// 报文内 TxPower（int8）
#define IBEACON_TX 0x00

/* ==================== 硬件配置（可选改） ==================== */

#ifndef STATUS_LED_PIN
#define STATUS_LED_PIN 2            // C3 SuperMini 板载灯一般是 8
#endif
#ifndef STATUS_LED_ACTIVE_LOW
#define STATUS_LED_ACTIVE_LOW 0     // 板载灯低电平点亮时改为 1
#endif
#ifndef STATUS_LED_ENABLE
#define STATUS_LED_ENABLE 1
#endif

/* ==================== 协议常量（不要改） ==================== */

#define COMPANY_ID_0 0x4C
#define COMPANY_ID_1 0x00
#define SVC_UUID_LO  0x64           // Service Data 的 16-bit UUID，小端
#define SVC_UUID_HI  0x73
#define SVC_PREFIX   0x0A           // Service Data 前缀字节

/* ==================== 运行状态 ==================== */

static char     devName[24]    = BEACON_NAME;
static uint16_t advTicks       = ADV_TICKS;
static uint8_t  ibeaconTx      = IBEACON_TX;
static esp_power_level_t txLevel = ESP_PWR_LVL_N12;
static bool     jitterOn       = false;
static uint8_t  sdTail[7]      = {0, 0, 0, 0, 0, 0, 0};

static bool wantRun    = false;
static bool advStarted = false;
static bool addrOk     = true;

static uint8_t  advBuf[31]; static uint8_t advLen = 0;
static uint8_t  rspBuf[31]; static uint8_t rspLen = 0;
static esp_ble_adv_params_t advParams;

static Preferences prefs;
static String      cmdBuf;

static uint32_t restartCount = 0;
static uint8_t  healFails    = 0;
static uint32_t lastHealMs   = 0;
static uint8_t  lastStatus   = 0;

static bool     ledOn = false;
static uint32_t ledMs = 0;

static volatile bool evAdvRaw  = false;
static volatile bool evRspRaw  = false;
static volatile bool evAdvStop = false;

/* ==================== GAP 事件 ==================== */

static void gapCallback(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param) {
    switch (event) {
        case ESP_GAP_BLE_ADV_DATA_RAW_SET_COMPLETE_EVT:      evAdvRaw  = true; break;
        case ESP_GAP_BLE_SCAN_RSP_DATA_RAW_SET_COMPLETE_EVT: evRspRaw  = true; break;
        case ESP_GAP_BLE_ADV_STOP_COMPLETE_EVT:              evAdvStop = true; advStarted = false; break;
        case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
            lastStatus = (uint8_t)param->adv_start_cmpl.status;
            advStarted = (param->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS);
            break;
        default: break;
    }
}

static bool waitFlag(volatile bool &flag, uint32_t timeoutMs) {
    uint32_t t0 = millis();
    while (!flag) {
        if (millis() - t0 > timeoutMs) return false;
        delay(2);
    }
    flag = false;
    return true;
}

static bool isStaticRandom(const uint8_t *a) {
    return (a[0] & 0xC0) == 0xC0;
}

/* ==================== 持久化 ==================== */

static void saveConfig() {
    prefs.begin("beacon", false);
    prefs.putString("name", devName);
    prefs.putBytes("mac", advMac, 6);
    prefs.putUShort("intv", advTicks);
    prefs.putChar("tptx", (int8_t)ibeaconTx);
    prefs.putChar("pwr", (int8_t)txLevel);
    prefs.putBool("jit", jitterOn);
    prefs.putBytes("sdt", sdTail, 7);
    prefs.end();
    Serial.println("[ok] 已保存到 NVS");
}

static void loadConfig() {
    prefs.begin("beacon", true);
    String s = prefs.getString("name", BEACON_NAME);
    s.toCharArray(devName, sizeof(devName));
    uint8_t tmp[6];
    if (prefs.getBytes("mac", tmp, 6) == 6) memcpy(advMac, tmp, 6);
    advTicks  = prefs.getUShort("intv", ADV_TICKS);
    ibeaconTx = (uint8_t)prefs.getChar("tptx", (int8_t)IBEACON_TX);
    txLevel   = (esp_power_level_t)prefs.getChar("pwr", (int8_t)ESP_PWR_LVL_N12);
    jitterOn  = prefs.getBool("jit", false);
    if (prefs.getBytes("sdt", tmp, 7) == 7) memcpy(sdTail, tmp, 7);
    prefs.end();

    if (!isStaticRandom(advMac)) {
        Serial.println("[warn] 地址不是静态随机类型，广播地址可能不可控");
    }
    Serial.printf("[cfg] name=%s intv=%u tx=%d\n", devName, (unsigned)advTicks, (int)ibeaconTx);
}

/* ==================== 报文构造 ==================== */

static void buildPayload() {
    // ---- ADV: Flags + 厂商自定义 + iBeacon ----
    advLen = 0;
    const uint8_t flags[] = {0x02, 0x01, 0x06};
    memcpy(advBuf, flags, sizeof(flags));
    advLen += sizeof(flags);

    const uint8_t head[] = {
        0x1A, 0xFF, COMPANY_ID_0, COMPANY_ID_1,   // len + type + Company ID
        0x02, 0x15                                // 子类型 + 数据长度 21
    };
    memcpy(advBuf + advLen, head, sizeof(head));
    advLen += sizeof(head);

    memcpy(advBuf + advLen, UUID16, 16); advLen += 16;
    advBuf[advLen++] = 0x00; advBuf[advLen++] = 0x00;   // Major
    advBuf[advLen++] = 0x00; advBuf[advLen++] = 0x00;   // Minor
    advBuf[advLen++] = ibeaconTx;

    // ---- SCAN_RSP: Service Data + 名字 ----
    rspLen = 0;
    const uint8_t sd[] = {
        0x11, 0x16, SVC_UUID_LO, SVC_UUID_HI,
        SVC_PREFIX,
        0, 0, 0, 0, 0, 0,        // 内嵌自身地址，下面填充
        0, 0, 0, 0, 0, 0, 0      // 尾部负载
    };
    memcpy(rspBuf, sd, sizeof(sd));
    rspLen = sizeof(sd);
    memcpy(rspBuf + 5, advMac, 6);
    memcpy(rspBuf + 11, sdTail, 7);

    uint8_t n = (uint8_t)strlen(devName);
    uint8_t maxN = (uint8_t)(31 - rspLen - 2);
    if (n > maxN) n = maxN;
    rspBuf[rspLen++] = (uint8_t)(n + 1);
    rspBuf[rspLen++] = 0x09;
    memcpy(rspBuf + rspLen, devName, n);
    rspLen += n;
}

static void initAdvParams() {
    memset(&advParams, 0, sizeof(advParams));
    if (jitterOn) {
        uint32_t lo = (uint32_t)advTicks * 95 / 100;
        uint32_t hi = (uint32_t)advTicks * 105 / 100;
        advParams.adv_int_min = (uint16_t)(lo < 0x20 ? 0x20 : lo);
        advParams.adv_int_max = (uint16_t)(hi > 0x4000 ? 0x4000 : hi);
    } else {
        advParams.adv_int_min = advTicks;
        advParams.adv_int_max = advTicks;
    }
    advParams.adv_type          = ADV_TYPE_IND;
    advParams.own_addr_type     = BLE_ADDR_TYPE_RANDOM;
    advParams.channel_map       = ADV_CHNL_ALL;
    advParams.adv_filter_policy = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY;
}

/* ==================== 启停 ==================== */

static bool startBeacon() {
    evAdvStop = false;
    esp_ble_gap_stop_advertising();
    waitFlag(evAdvStop, 800);          // 首次启动超时属正常
    advStarted = false;
    delay(20);

    esp_bd_addr_t a;
    memcpy(a, advMac, 6);
    addrOk = false;
    for (int i = 0; i < 5; i++) {
        if (esp_ble_gap_set_rand_addr(a) == ESP_OK) { addrOk = true; break; }
        Serial.printf("[warn] set_rand_addr 重试 %d/5\n", i + 1);
        delay(30);
    }
    if (!addrOk) {
        Serial.println("[ERR] 随机地址设置失败：实际地址为 efuse 地址，");
        Serial.println("      Service Data 内嵌地址将与广播地址不一致");
    }

    buildPayload();
    initAdvParams();

    evAdvRaw = false;
    if (esp_ble_gap_config_adv_data_raw(advBuf, advLen) != ESP_OK) { wantRun = false; return false; }
    if (!waitFlag(evAdvRaw, 1200)) { Serial.println("[ERR] ADV 下发超时"); wantRun = false; return false; }

    evRspRaw = false;
    if (esp_ble_gap_config_scan_rsp_data_raw(rspBuf, rspLen) != ESP_OK) { wantRun = false; return false; }
    if (!waitFlag(evRspRaw, 1200)) { Serial.println("[ERR] SCAN_RSP 下发超时"); wantRun = false; return false; }

    esp_ble_tx_power_set(ESP_BLE_PWR_TYPE_ADV, txLevel);

    if (esp_ble_gap_start_advertising(&advParams) != ESP_OK) { wantRun = false; return false; }
    uint32_t t0 = millis();
    while (!advStarted && millis() - t0 < 1500) delay(5);
    if (!advStarted) {
        Serial.printf("[ERR] 广播启动失败 status=%u\n", (unsigned)lastStatus);
        wantRun = false;
        return false;
    }

    wantRun = true;
    healFails = 0;
    Serial.printf("[ok] adv=%u rsp=%u name=%s intv=%ums\n",
                  advLen, rspLen, devName, (unsigned)((uint32_t)advTicks * 5 / 8));
    return true;
}

static void stopBeacon() {
    wantRun = false;
    evAdvStop = false;
    esp_ble_gap_stop_advertising();
    waitFlag(evAdvStop, 800);
    advStarted = false;
    Serial.println("[ok] 已停止");
}

/* ==================== 功率换算 ==================== */

static int txDbm() {
#if defined(CONFIG_IDF_TARGET_ESP32S3) || defined(CONFIG_IDF_TARGET_ESP32C3) || \
    defined(CONFIG_IDF_TARGET_ESP32C6)  || defined(CONFIG_IDF_TARGET_ESP32H2)
    return -24 + (int)txLevel * 3;
#else
    return -12 + (int)txLevel * 3;
#endif
}

static esp_power_level_t dbmToLevel(int dbm) {
#if defined(CONFIG_IDF_TARGET_ESP32S3) || defined(CONFIG_IDF_TARGET_ESP32C3) || \
    defined(CONFIG_IDF_TARGET_ESP32C6)  || defined(CONFIG_IDF_TARGET_ESP32H2)
    if (dbm <= -24) return ESP_PWR_LVL_N24;
    if (dbm <= -21) return ESP_PWR_LVL_N21;
    if (dbm <= -18) return ESP_PWR_LVL_N18;
    if (dbm <= -15) return ESP_PWR_LVL_N15;
    if (dbm <= -12) return ESP_PWR_LVL_N12;
    if (dbm <=  -9) return ESP_PWR_LVL_N9;
    if (dbm <=  -6) return ESP_PWR_LVL_N6;
    if (dbm <=  -3) return ESP_PWR_LVL_N3;
    if (dbm <=   0) return ESP_PWR_LVL_N0;
    if (dbm <=   3) return ESP_PWR_LVL_P3;
    if (dbm <=   6) return ESP_PWR_LVL_P6;
    if (dbm <=   9) return ESP_PWR_LVL_P9;
    if (dbm <=  12) return ESP_PWR_LVL_P12;
    if (dbm <=  15) return ESP_PWR_LVL_P15;
    if (dbm <=  18) return ESP_PWR_LVL_P18;
    return ESP_PWR_LVL_P21;
#else
    if (dbm <= -12) return ESP_PWR_LVL_N12;
    if (dbm <=  -9) return ESP_PWR_LVL_N9;
    if (dbm <=  -6) return ESP_PWR_LVL_N6;
    if (dbm <=  -3) return ESP_PWR_LVL_N3;
    if (dbm <=   0) return ESP_PWR_LVL_N0;
    if (dbm <=   3) return ESP_PWR_LVL_P3;
    if (dbm <=   6) return ESP_PWR_LVL_P6;
    return ESP_PWR_LVL_P9;
#endif
}

/* ==================== 输出 ==================== */

static void printHex(const char *tag, const uint8_t *buf, uint8_t len) {
    Serial.printf("%s (%u): ", tag, (unsigned)len);
    for (uint8_t i = 0; i < len; i++) Serial.printf("%02X", buf[i]);
    Serial.println();
}

static void printInfo() {
    Serial.printf("fw       : %s\n", FW_VERSION);
    Serial.printf("chip     : %s\n", ESP.getChipModel());
    Serial.printf("heap     : %u\n", (unsigned)ESP.getFreeHeap());
    Serial.printf("uptime   : %lu s\n", (unsigned long)(millis() / 1000));
    Serial.printf("mac      : %02X:%02X:%02X:%02X:%02X:%02X%s\n",
                  advMac[0], advMac[1], advMac[2], advMac[3], advMac[4], advMac[5],
                  addrOk ? "" : "  <未生效>");
    Serial.printf("name     : %s\n", devName);
    Serial.printf("interval : %u tick (%ums), jitter=%d\n",
                  (unsigned)advTicks, (unsigned)((uint32_t)advTicks * 5 / 8), (int)jitterOn);
    Serial.printf("txpower  : %d dBm (lvl %d)\n", txDbm(), (int)txLevel);
    Serial.printf("ibeacon  : tx=%d\n", (int)(int8_t)ibeaconTx);
    Serial.printf("state    : %s%s\n", advStarted ? "running" : "stopped",
                  (wantRun && !advStarted) ? "  <意图运行但未启动>" : "");
}

static void printStats() {
    Serial.printf("restarts : %u\n", (unsigned)restartCount);
    Serial.printf("healFail : %u\n", (unsigned)healFails);
    Serial.printf("lastStat : %u\n", (unsigned)lastStatus);
    Serial.printf("wantRun  : %d\n", (int)wantRun);
}

static void selfTest() {
    buildPayload();
    int fail = 0;
    bool t;

    t = advLen <= 31;
    Serial.printf("[%s] ADV 长度 %u <= 31\n", t ? "PASS" : "FAIL", advLen); fail += !t;

    t = rspLen <= 31;
    Serial.printf("[%s] RSP 长度 %u <= 31\n", t ? "PASS" : "FAIL", rspLen); fail += !t;

    t = isStaticRandom(advMac);
    Serial.printf("[%s] 地址为静态随机类型\n", t ? "PASS" : "FAIL"); fail += !t;

    t = addrOk;
    Serial.printf("[%s] 随机地址已生效\n", t ? "PASS" : "FAIL"); fail += !t;

    t = (rspLen > 11) && (memcmp(rspBuf + 5, advMac, 6) == 0);
    Serial.printf("[%s] Service Data 内嵌地址与广播地址一致\n", t ? "PASS" : "FAIL"); fail += !t;

    t = advStarted;
    Serial.printf("[%s] 广播已启动\n", t ? "PASS" : "FAIL"); fail += !t;

    Serial.printf("---- %d FAIL ----\n", fail);
}

static void printHelp() {
    Serial.println("help                    指令表");
    Serial.println("info                    当前参数与真实状态");
    Serial.println("stats                   重启/自愈计数");
    Serial.println("raw                     打印 ADV / RSP 十六进制");
    Serial.println("selftest                结构自检");
    Serial.println("start / stop            启停广播");
    Serial.println("name <str>              改设备名");
    Serial.println("mac AA:BB:CC:DD:EE:FF   改广播地址（首字节 C0~FF）");
    Serial.println("macauto                 随机生成合法地址");
    Serial.println("int <ms>                改间隔（20~10240）");
    Serial.println("jitter on|off           间隔 ±5% 抖动");
    Serial.println("tp <-24..21>            改发射功率 dBm");
    Serial.println("sd7 <14位hex>           改 Service Data 尾 7 字节");
    Serial.println("save / default         存 NVS / 恢复默认");
    Serial.println("reboot                  软重启");
}

/* ==================== 指令 ==================== */

static void handleCmd(String s) {
    s.trim();
    if (!s.length()) return;
    int sp = s.indexOf(' ');
    String cmd = (sp < 0) ? s : s.substring(0, sp);
    String arg = (sp < 0) ? String("") : s.substring(sp + 1);
    cmd.toLowerCase();
    arg.trim();

    if (cmd == "help")        printHelp();
    else if (cmd == "info")   printInfo();
    else if (cmd == "stats")  printStats();
    else if (cmd == "selftest") selfTest();
    else if (cmd == "raw") {
        buildPayload();
        printHex("ADV", advBuf, advLen);
        printHex("RSP", rspBuf, rspLen);
    }
    else if (cmd == "start")  startBeacon();
    else if (cmd == "stop")   stopBeacon();
    else if (cmd == "save")   saveConfig();
    else if (cmd == "reboot") { delay(100); esp_restart(); }
    else if (cmd == "default") {
        strcpy(devName, BEACON_NAME);
        advTicks = ADV_TICKS;
        ibeaconTx = IBEACON_TX;
        txLevel = ESP_PWR_LVL_N12;
        jitterOn = false;
        memset(sdTail, 0, sizeof(sdTail));
        memcpy(advMac, (const uint8_t[]){0xE0,0x00,0x00,0x00,0x00,0x00}, 6);
        startBeacon();
        saveConfig();
    }
    else if (cmd == "name") {
        if (!arg.length()) { Serial.println("[err] 缺参数"); return; }
        arg.toCharArray(devName, sizeof(devName));
        if (startBeacon()) saveConfig();
    }
    else if (cmd == "mac") {
        unsigned int a[6];
        if (sscanf(arg.c_str(), "%x:%x:%x:%x:%x:%x", &a[0],&a[1],&a[2],&a[3],&a[4],&a[5]) != 6) {
            Serial.println("[err] 格式 AA:BB:CC:DD:EE:FF"); return;
        }
        for (int i = 0; i < 6; i++) if (a[i] > 0xFF) { Serial.println("[err] 每段 00~FF"); return; }
        uint8_t n[6];
        for (int i = 0; i < 6; i++) n[i] = (uint8_t)a[i];
        if (!isStaticRandom(n)) { Serial.println("[err] 必须是静态随机地址"); return; }
        memcpy(advMac, n, 6);
        if (startBeacon()) saveConfig();
    }
    else if (cmd == "macauto") {
        for (int i = 0; i < 6; i++) advMac[i] = (uint8_t)esp_random();
        advMac[0] = 0xC0 | (advMac[0] & 0x3F);
        if (startBeacon()) saveConfig();
    }
    else if (cmd == "int") {
        long ms = arg.toInt();
        if (ms < 20 || ms > 10240) { Serial.println("[err] 20~10240 ms"); return; }
        advTicks = (uint16_t)((ms * 8L) / 5L);
        if (startBeacon()) saveConfig();
    }
    else if (cmd == "jitter") {
        if (arg == "on") jitterOn = true;
        else if (arg == "off") jitterOn = false;
        else { Serial.println("[err] jitter on|off"); return; }
        if (startBeacon()) saveConfig();
    }
    else if (cmd == "tp") {
        int dbm = arg.toInt();
        if (dbm < -24 || dbm > 21) { Serial.println("[err] -24~21 dBm"); return; }
        txLevel = dbmToLevel(dbm);
        if (startBeacon()) saveConfig();
    }
    else if (cmd == "sd7") {
        if (arg.length() != 14) { Serial.println("[err] 需要 14 位十六进制"); return; }
        uint8_t t[7];
        for (int i = 0; i < 7; i++) {
            char h[3] = { arg[i*2], arg[i*2+1], 0 };
            if (!isxdigit((int)h[0]) || !isxdigit((int)h[1])) { Serial.println("[err] 非十六进制"); return; }
            t[i] = (uint8_t)strtoul(h, nullptr, 16);
        }
        memcpy(sdTail, t, 7);
        if (startBeacon()) saveConfig();
    }
    else Serial.println("[err] 未知指令，输入 help");
}

/* ==================== 状态灯 + 自愈 ==================== */

static void ledWrite(bool on) {
#if STATUS_LED_ENABLE
    if (STATUS_LED_PIN < 0) return;
    digitalWrite(STATUS_LED_PIN, (STATUS_LED_ACTIVE_LOW ? !on : on) ? HIGH : LOW);
#else
    (void)on;
#endif
}

static void serviceLed() {
#if STATUS_LED_ENABLE
    if (STATUS_LED_PIN < 0) return;
    uint32_t period = advStarted ? 1000 : 120;   // 正常慢闪，异常急闪
    if (millis() - ledMs >= period) {
        ledMs = millis();
        ledOn = !ledOn;
        ledWrite(ledOn);
    }
#endif
}

static void serviceHeal() {
    if (millis() - lastHealMs < 5000) return;
    lastHealMs = millis();
    if (!wantRun || advStarted) return;

    Serial.println("[heal] 广播未运行，重试");
    healFails++;
    if (!startBeacon()) {
        restartCount++;
        wantRun = true;
        if (healFails >= 20) { delay(200); esp_restart(); }
    }
}

/* ==================== 入口 ==================== */

void setup() {
    Serial.begin(115200);
    delay(400);
    Serial.printf("\niBeacon clone %s\n", FW_VERSION);

#if STATUS_LED_ENABLE
    if (STATUS_LED_PIN >= 0) pinMode(STATUS_LED_PIN, OUTPUT);
#endif

    BLEDevice::init("");
    esp_ble_gap_register_callback(gapCallback);

    loadConfig();
    if (!startBeacon()) {
        Serial.println("[warn] 启动失败，交给自愈重试");
        wantRun = true;
    }
    Serial.println("输入 help 查看指令");
}

void loop() {
    while (Serial.available()) {
        char c = (char)Serial.read();
        if (c == '\r') continue;
        if (c == '\n') { handleCmd(cmdBuf); cmdBuf = ""; }
        else if (cmdBuf.length() < 96) cmdBuf += c;
    }
    serviceLed();
    serviceHeal();
    delay(5);
}