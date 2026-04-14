#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Preferences.h>
#include <Adafruit_GC9A01A.h>
#include <SPI.h>
#include <time.h>
#include <Wire.h>
#include <Adafruit_Sensor.h>
#include <Adafruit_TSL2561_U.h>
#include "Audio.h"
#include <lvgl.h>
#include <LittleFS.h>
#include "esp_flash.h"
#include "esp_partition.h"

// --- Hardware Pins (ESP32-S3 N16R8 Safe Pins) ---
#define TFT_CS    10
#define TFT_DC    9
#define TFT_RST   8
#define TFT_SCL   12
#define TFT_SDA   11
#define VIBRATOR_PIN 7
#define SOS_BUTTON_PIN 1
#define JOY_Y_PIN 5
#define JOY_SW_PIN 6
#define I2S_BCLK 14
#define I2S_LRC  15
#define I2S_DOUT 16
#define I2C_SDA  38
#define I2C_SCL  39

// --- Configuration ---
const char* ssid = "AndroidAP_9951";
const char* password = "20202020";
const String serverBaseUrl = "http://10.179.26.102:3001/v1";

// --- Global Objects ---
Adafruit_GC9A01A tft = Adafruit_GC9A01A(TFT_CS, TFT_DC, TFT_RST);
Adafruit_TSL2561_Unified tsl = Adafruit_TSL2561_Unified(TSL2561_ADDR_FLOAT, 12345);
Preferences preferences;
Audio audio;

// --- FreeRTOS Handles ---
SemaphoreHandle_t stateMutex;
TaskHandle_t hConnectivity, hUI, hSystemMonitor, hSecurity, hAudio;

// --- Shared State (Protected by stateMutex) ---
enum ScreenState { BOOT, UNASSIGNED, DASHBOARD, MESSAGE, SOS_ACTIVE, SOS_REPLY, VALIDATING, ERROR_SCREEN };
ScreenState currentScreen = BOOT;
float brightnessFactor = 1.0;
String currentDeviceId = "";
String lastCheckTime = "";
bool voiceEnabled = false; 
String msgId = "", msgTitle = "", msgContent = "", msgValue = "";
String lastProcessedNotifId = "", audioUrlToPlay = "";
bool needsRefresh = false; ScreenState lastScreen = BOOT; 
lv_obj_t * ui_msg_cont = NULL; lv_obj_t * ui_msg_lbl = NULL; lv_obj_t * ui_msg_scroll = NULL;
lv_obj_t *ui_dim_layer = NULL;

// --- Audio-Key Playlist ---
#include <vector>
std::vector<String> audioPlaylist;
bool isAudioPlaying = false;
void handleVoiceTrigger(String type, String val);
bool containsTamil(const char* text);

#define TAMIL_FONT_SIZE 35000 
#define F_ADDR 0x310000       

// LVGL Shared State
lv_display_t * disp;
lv_font_t * font_tamil = NULL;
lv_font_t * font_hindi = NULL;
uint8_t * font_buffer = NULL; 
uint8_t * hindi_font_buffer = NULL; 
lv_obj_t * ui_screen = NULL;
lv_obj_t * ui_dashboard_cont = NULL;
lv_obj_t * ui_time_lbl = NULL;
uint32_t real_font_size = 0; 
uint32_t real_hindi_size = 0;
uint32_t active_mem_size = 0;

// --- LVGL Drivers ---
void my_disp_flush(lv_display_t * disp, const lv_area_t * area, uint8_t * px_map) {
  uint32_t w = (area->x2 - area->x1 + 1);
  uint32_t h = (area->y2 - area->y1 + 1);
  tft.drawRGBBitmap(area->x1, area->y1, (uint16_t *)px_map, w, h);
  lv_display_flush_ready(disp);
}

static void * fs_open_cb(lv_fs_drv_t * drv, const char * path, lv_fs_mode_t mode) {
  File * f = new File(LittleFS.open(path, mode == LV_FS_MODE_WR ? "w" : "r"));
  if (!*f) { delete f; return NULL; }
  return (void *)f;
}
static lv_fs_res_t fs_close_cb(lv_fs_drv_t * drv, void * file_p) {
  File * f = (File *)file_p; f->close(); delete f; return LV_FS_RES_OK;
}
static lv_fs_res_t fs_read_cb(lv_fs_drv_t * drv, void * file_p, void * buf, uint32_t btr, uint32_t * br) {
  File * f = (File *)file_p; *br = f->read((uint8_t *)buf, btr); return LV_FS_RES_OK;
}
static lv_fs_res_t fs_seek_cb(lv_fs_drv_t * drv, void * file_p, uint32_t pos, lv_fs_whence_t whence) {
  File * f = (File *)file_p; 
  SeekMode m = (whence == LV_FS_SEEK_SET) ? SeekSet : (whence == LV_FS_SEEK_CUR) ? SeekCur : SeekEnd;
  f->seek(pos, m); return LV_FS_RES_OK;
}
static lv_fs_res_t fs_tell_cb(lv_fs_drv_t * drv, void * file_p, uint32_t * pos_p) {
  File * f = (File *)file_p; *pos_p = f->position(); return LV_FS_RES_OK;
}

// --- Memory FS Driver (M:) ---
static uint32_t mem_pos = 0;
static void * mem_open_cb(lv_fs_drv_t * drv, const char * path, lv_fs_mode_t mode) { 
    mem_pos = 0; 
    if (strstr(path, "hindi")) {
        active_mem_size = real_hindi_size;
        return hindi_font_buffer;
    }
    active_mem_size = real_font_size;
    return font_buffer; 
}
static lv_fs_res_t mem_close_cb(lv_fs_drv_t * drv, void * file_p) { return LV_FS_RES_OK; }
static lv_fs_res_t mem_read_cb(lv_fs_drv_t * drv, void * file_p, void * buf, uint32_t btr, uint32_t * br) {
    if (mem_pos + btr > active_mem_size) btr = active_mem_size - mem_pos;
    memcpy(buf, (uint8_t*)file_p + mem_pos, btr); mem_pos += btr; *br = btr; return LV_FS_RES_OK;
}
static lv_fs_res_t mem_seek_cb(lv_fs_drv_t * drv, void * file_p, uint32_t pos, lv_fs_whence_t whence) {
    if(whence == LV_FS_SEEK_SET) mem_pos = pos;
    else if(whence == LV_FS_SEEK_CUR) mem_pos += pos;
    else if(whence == LV_FS_SEEK_END) mem_pos = active_mem_size - pos;
    return LV_FS_RES_OK;
}
static lv_fs_res_t mem_tell_cb(lv_fs_drv_t * drv, void * file_p, uint32_t * pos_p) {
    *pos_p = mem_pos; return LV_FS_RES_OK;
}

// --- Function Prototypes ---
void drawBootScreen(String msg);
void drawUnassignedScreen();
void drawValidatingScreen();
void drawErrorScreen();
void drawDashboard();
void drawSOS();
void drawSOSReply();
void updateClock(bool force);
void fetchPassengerDetails(String id);
void checkNotifications(String id);
void drawMessageUI();
void clearDeviceData();
void acknowledgeNotification(String deviceId, String notificationId);
bool registerDevice(String id, String lang);
void drawWiFiSymbol(int x, int y);
void drawBatterySymbol(int x, int y);
String formatDeviceId(String input);
String get_text(String key, String lang);
bool containsHindi(const char* text);

String urlEncode(String str) {
  String encodedString = "";
  for (int i = 0; i < str.length(); i++) {
    char c = str.charAt(i);
    if (isalnum(c)) { encodedString += c; }
    else { encodedString += "%"; String hex = String(c, HEX); if (hex.length() < 2) encodedString += "0"; encodedString += hex; }
  }
  return encodedString;
}

String get_text(String key, String lang) {
  if (lang == "ta") {
    if (key == "boarding") return "ஏறுதல்: ";
    if (key == "gate") return "வாயில்: ";
    if (key == "term") return "முனையம்: ";
    if (key == "sos_alert") return "அவசர எச்சரிக்கை!";
    if (key == "help_coming") return "உதவி வருகிறது...";
    if (key == "unassigned") return "ஒதுக்கப்படவில்லை";
    if (key == "new_message") return "புதிய செய்தி";
    if (key == "ack_yes") return "உறுதிப்படுத்த 'YES' என்க";
    if (key == "booting") return "அமைப்பு தொடங்குகிறது...";
  }
  if (lang == "hi") {
    if (key == "boarding") return "बोर्डिंग: ";
    if (key == "gate") return "गेट: ";
    if (key == "term") return "टर्मिनल: ";
    if (key == "sos_alert") return "एसओएस अलर्ट!";
    if (key == "help_coming") return "मदद आ रही है...";
    if (key == "unassigned") return "अनिर्दिष्ट";
    if (key == "new_message") return "नया संदेश";
    if (key == "ack_yes") return "पुष्टि करें";
    if (key == "booting") return "बूट हो रहा है...";
  }
  if (key == "boarding") return "Boarding: ";
  if (key == "gate") return "Gate: ";
  if (key == "term") return "Term: ";
  if (key == "sos_alert") return "SOS ALERT!";
  if (key == "help_coming") return "HELP COMING...";
  if (key == "unassigned") return "UNASSIGNED";
  if (key == "new_message") return "NEW MESSAGE";
  if (key == "ack_yes") return "Type 'YES' to Ack";
  if (key == "booting") return "System Booting...";
  return key;
}

String formatDeviceId(String input) {
  if (input.startsWith("ATAB-")) return input;
  String num = "";
  for(int i=0; i<input.length(); i++) { if(isdigit(input[i])) num += input[i]; }
  while (num.length() < 12) { num = "0" + num; }
  return "ATAB-" + num;
}

// --- Task: HMI / UI (Core 1) ---
void taskUI(void *pvParameters) {
  tft.begin();
  tft.setRotation(0);
  tft.fillScreen(GC9A01A_BLACK);
  lv_init();
  
  uint32_t buf_size = 240 * 40;
  lv_color_t * buf1 = (lv_color_t *)heap_caps_malloc(buf_size * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
  lv_color_t * buf2 = (lv_color_t *)heap_caps_malloc(buf_size * sizeof(lv_color_t), MALLOC_CAP_SPIRAM);
  
  disp = lv_display_create(240, 240);
  lv_display_set_flush_cb(disp, my_disp_flush);
  lv_display_set_buffers(disp, buf1, buf2, buf_size * sizeof(lv_color_t), LV_DISPLAY_RENDER_MODE_PARTIAL);
  
  static lv_fs_drv_t fs_drv;
  lv_fs_drv_init(&fs_drv);
  fs_drv.letter = 'S';
  fs_drv.open_cb = fs_open_cb;
  fs_drv.close_cb = fs_close_cb;
  fs_drv.read_cb = fs_read_cb;
  fs_drv.seek_cb = fs_seek_cb;
  fs_drv.tell_cb = fs_tell_cb;
  lv_fs_drv_register(&fs_drv);

  static lv_fs_drv_t mem_drv;
  lv_fs_drv_init(&mem_drv);
  mem_drv.letter = 'M';
  mem_drv.open_cb = mem_open_cb;
  mem_drv.close_cb = mem_close_cb;
  mem_drv.read_cb = mem_read_cb;
  mem_drv.seek_cb = mem_seek_cb;
  mem_drv.tell_cb = mem_tell_cb;
  lv_fs_drv_register(&mem_drv);

  font_buffer = (uint8_t *)heap_caps_malloc(TAMIL_FONT_SIZE + 512, MALLOC_CAP_SPIRAM);
  hindi_font_buffer = (uint8_t *)heap_caps_malloc(TAMIL_FONT_SIZE + 512, MALLOC_CAP_SPIRAM); 
  
  const char* fontPath = LittleFS.exists("/assets/TAMIL_22.bin") ? "/assets/TAMIL_22.bin" : "/TAMIL_22.bin";
  if (font_buffer && LittleFS.exists(fontPath)) {
    File f = LittleFS.open(fontPath, "r");
    real_font_size = f.size();
    f.read(font_buffer, real_font_size);
    f.close();
    font_tamil = lv_binfont_create("M:tamil_font"); 
    if (font_tamil) Serial.println("✅ Tamil Font (22px) READY");
  }

  const char* hindiPath = LittleFS.exists("/assets/HINDI_16.bin") ? "/assets/HINDI_16.bin" : "/HINDI_16.bin";
  if (hindi_font_buffer && LittleFS.exists(hindiPath)) {
    File f = LittleFS.open(hindiPath, "r");
    real_hindi_size = f.size();
    f.read(hindi_font_buffer, real_hindi_size);
    f.close();
    font_hindi = lv_binfont_create("M:hindi_font"); 
    if (font_hindi) Serial.println("✅ Hindi Font (16px) READY");
  }

  ui_screen = lv_screen_active();

  for(;;) {
    lv_tick_inc(5); 
    lv_timer_handler();
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    bool forceFullRefresh = (currentScreen != lastScreen) || needsRefresh;
    ScreenState screen = currentScreen;
    lastScreen = screen;
    needsRefresh = false;
    xSemaphoreGive(stateMutex);

    if (forceFullRefresh) {
      lv_obj_clean(ui_screen);
      ui_dashboard_cont = NULL;
      ui_time_lbl = NULL;
      switch(screen) {
        case BOOT: drawBootScreen(get_text("booting", preferences.getString("pLang", "en"))); break;
        case UNASSIGNED: drawUnassignedScreen(); break;
        case DASHBOARD: drawDashboard(); break;
        case SOS_ACTIVE: drawSOS(); break;
        case SOS_REPLY: drawSOSReply(); break;
        case VALIDATING: drawValidatingScreen(); break;
        case ERROR_SCREEN: drawErrorScreen(); break;
        case MESSAGE: {
          drawMessageUI();
          digitalWrite(VIBRATOR_PIN, HIGH); 
          break;
        }
      }
    }
    if (ui_dim_layer == NULL) {
      ui_dim_layer = lv_obj_create(lv_layer_top()); 
      lv_obj_set_size(ui_dim_layer, 240, 240);
      lv_obj_set_style_bg_color(ui_dim_layer, lv_color_hex(0x000000), 0);
      lv_obj_set_style_border_width(ui_dim_layer, 0, 0);
      lv_obj_set_style_radius(ui_dim_layer, 0, 0);
    }
    
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    float factor = brightnessFactor;
    xSemaphoreGive(stateMutex);
    
    int opa = (1.0 - factor) * 200; 
    lv_obj_set_style_bg_opa(ui_dim_layer, opa, 0);

    if (screen == DASHBOARD && ui_time_lbl != NULL) updateClock(false);
    vTaskDelay(pdMS_TO_TICKS(5)); 
  }
}

void taskSystemMonitor(void *pvParameters) {
  bool tslFound = tsl.begin();
  if(tslFound) {
    tsl.enableAutoRange(true);
    tsl.setIntegrationTime(TSL2561_INTEGRATIONTIME_13MS);
  }
  for(;;) {
    if (tslFound) {
      sensors_event_t event;
      tsl.getEvent(&event);
      if (event.light) {
        float lux = event.light;
        float newFactor = (lux < 10) ? 0.2 : (lux < 50) ? 0.4 : (lux < 200) ? 0.7 : 1.0;
        xSemaphoreTake(stateMutex, portMAX_DELAY);
        if (abs(newFactor - brightnessFactor) > 0.1) { brightnessFactor = newFactor; needsRefresh = true; }
        xSemaphoreGive(stateMutex);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(2000));
  }
}

void taskConnectivity(void *pvParameters) {
  WiFi.begin(ssid, password);
  while (WiFi.status() != WL_CONNECTED) vTaskDelay(pdMS_TO_TICKS(500));
  configTime(19800, 0, "pool.ntp.org");
  for(;;) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    String devId = currentDeviceId;
    xSemaphoreGive(stateMutex);
    if (devId.length() > 0 && WiFi.status() == WL_CONNECTED) {
      static int detailCounter = 0;
      if (detailCounter == 0) fetchPassengerDetails(devId);
      detailCounter = (detailCounter + 1) % 8;
      checkNotifications(devId);
    }
    vTaskDelay(pdMS_TO_TICKS(5000)); 
  }
}

void taskSecurity(void *pvParameters) {
  for(;;) {
    if (Serial.available() > 0) {
      String input = Serial.readStringUntil('\n'); input.trim();
      if (input.endsWith("\r")) input.remove(input.length()-1); 
      
      if (input.equalsIgnoreCase("DELETE") || input.equalsIgnoreCase("RESET")) {
        Serial.println("⚠️ Clearing Device Data from Flash...");
          preferences.clear();
          clearDeviceData(); 
      }
      else if (input.equalsIgnoreCase("YES") && currentScreen == MESSAGE) {
        Serial.println("✅ Acknowledging notification via Terminal...");
        acknowledgeNotification(currentDeviceId, msgId);
        lastProcessedNotifId = msgId; currentScreen = DASHBOARD; needsRefresh = true; msgId = ""; digitalWrite(VIBRATOR_PIN, LOW);
      } else if (input.length() > 0) {
        if (currentDeviceId.length() > 0) {
            Serial.println("❌ ERROR: Device is already assigned! Type 'RESET' to unregister first.");
        } 
        else {
            String idPart = input; String langPart = "en";
            int commaIdx = input.indexOf(',');
            if (commaIdx > 0) { 
                idPart = input.substring(0, commaIdx); 
                langPart = input.substring(commaIdx + 1); 
                langPart.trim(); 
            }
            String formattedId = formatDeviceId(idPart);
            Serial.print("🚀 Registering Device: "); Serial.print(formattedId); Serial.print(" Language: "); Serial.println(langPart);
            xSemaphoreTake(stateMutex, portMAX_DELAY);
            currentScreen = VALIDATING; needsRefresh = true; 
            xSemaphoreGive(stateMutex);
            bool success = registerDevice(formattedId, langPart);
            if (success) {
                xSemaphoreTake(stateMutex, portMAX_DELAY);
                currentDeviceId = formattedId; lastCheckTime = ""; lastProcessedNotifId = ""; 
                preferences.putString("deviceId", formattedId);
                preferences.putString("pLang", langPart);
                currentScreen = DASHBOARD; needsRefresh = true;
                xSemaphoreGive(stateMutex);
            } else {
                xSemaphoreTake(stateMutex, portMAX_DELAY);
                currentScreen = ERROR_SCREEN; needsRefresh = true;
                xSemaphoreGive(stateMutex);
                vTaskDelay(pdMS_TO_TICKS(5000)); 
                xSemaphoreTake(stateMutex, portMAX_DELAY);
                currentScreen = UNASSIGNED; needsRefresh = true;
                xSemaphoreGive(stateMutex);
            }
        }
      }
    }
    int sosRaw = digitalRead(SOS_BUTTON_PIN);
    int ackRaw = digitalRead(JOY_SW_PIN);
    if (sosRaw == LOW) {
      vTaskDelay(pdMS_TO_TICKS(500));
      if (digitalRead(SOS_BUTTON_PIN) == LOW) {
          xSemaphoreTake(stateMutex, portMAX_DELAY); ScreenState s = currentScreen; xSemaphoreGive(stateMutex);
          if (s != SOS_ACTIVE && s != SOS_REPLY && currentDeviceId.length() > 0) {
            Serial.println("🚨 SOS TRIGGERED! Sending Emergency Request...");
            xSemaphoreTake(stateMutex, portMAX_DELAY); currentScreen = SOS_ACTIVE; needsRefresh = true; xSemaphoreGive(stateMutex);
            digitalWrite(VIBRATOR_PIN, HIGH);
            vTaskDelay(pdMS_TO_TICKS(3000));
            digitalWrite(VIBRATOR_PIN, LOW);
            HTTPClient http;
            http.begin(serverBaseUrl + "/sos");
            String lang = preferences.getString("pLang", "en");
            String sosTitle = (lang == "ta") ? "அவசரம்" : "SOS";
            String sosMsg = (lang == "ta") ? "அவசர உதவி தேவை!" : "Emergency Help Needed!";
            String payload = "{\"device_id\":\"" + currentDeviceId + "\", \"title\":\"" + sosTitle + "\", \"message\":\"" + sosMsg + "\", \"direction\":\"inbound\", \"priority\":\"high\"}";
            int code = http.POST(payload);
            http.end();
            if (code > 0) {
              xSemaphoreTake(stateMutex, portMAX_DELAY); currentScreen = SOS_REPLY; needsRefresh = true; xSemaphoreGive(stateMutex);
              digitalWrite(VIBRATOR_PIN, HIGH);
              vTaskDelay(pdMS_TO_TICKS(10000));
              digitalWrite(VIBRATOR_PIN, LOW);
            }
            xSemaphoreTake(stateMutex, portMAX_DELAY); currentScreen = DASHBOARD; needsRefresh = true; xSemaphoreGive(stateMutex);
            while(digitalRead(SOS_BUTTON_PIN) == LOW) { vTaskDelay(pdMS_TO_TICKS(10)); }
          }
      }
    }
    if (ackRaw == LOW) {
        vTaskDelay(pdMS_TO_TICKS(50)); 
        if (digitalRead(JOY_SW_PIN) == LOW) {
            if (currentScreen == MESSAGE) {
                Serial.println("👆 CENTER PUSH: Terminating Alert & Acknowledging...");
                digitalWrite(VIBRATOR_PIN, LOW); 
                acknowledgeNotification(currentDeviceId, msgId);
                xSemaphoreTake(stateMutex, portMAX_DELAY);
                lastProcessedNotifId = msgId; currentScreen = DASHBOARD; needsRefresh = true;
                msgId = ""; ui_msg_cont = NULL; ui_msg_scroll = NULL; 
                xSemaphoreGive(stateMutex);
                audio.stopSong(); 
            } else if (currentScreen == SOS_ACTIVE || currentScreen == SOS_REPLY) {
                xSemaphoreTake(stateMutex, portMAX_DELAY);
                currentScreen = DASHBOARD; needsRefresh = true;
                digitalWrite(VIBRATOR_PIN, LOW);
                xSemaphoreGive(stateMutex);
            }
            int waitCount = 0;
            while(digitalRead(JOY_SW_PIN) == LOW && waitCount < 200) { vTaskDelay(pdMS_TO_TICKS(10)); waitCount++; }
        }
    }
   if (currentScreen == MESSAGE && ui_msg_scroll != NULL) {
        int yVal = analogRead(JOY_Y_PIN);
        static bool joyReset = true; 
        if (yVal < 1200 && joyReset) {   
            lv_obj_scroll_by(ui_msg_scroll, 0, -50, LV_ANIM_ON); 
            joyReset = false; 
        }
        else if (yVal > 3000 && joyReset) {   
            lv_obj_scroll_by(ui_msg_scroll, 0, 50, LV_ANIM_ON);
            joyReset = false; 
        }
        else if (yVal >= 1200 && yVal <= 3000) {
            joyReset = true; 
        }
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void audio_eof_mp3(const char *info) {
  isAudioPlaying = false;
}

void taskAudio(void *pvParameters) {
  audio.setPinout(I2S_BCLK, I2S_LRC, I2S_DOUT); 
  audio.setVolume(17); 
  Serial.print("🧠 PSRAM Size: "); Serial.print(ESP.getPsramSize() / 1024); Serial.println(" KB");
  for(;;) {
    audio.loop();
    if(!audio.isRunning() && !audioPlaylist.empty()) {
        String clipUrl = audioPlaylist[0]; 
        if (audio.connecttohost(clipUrl.c_str())) {
          Serial.println("✅ Audio: Decoder STARTED (Streaming)");
            audioPlaylist.erase(audioPlaylist.begin()); 
        } else {
          Serial.print("❌ Stream Failed: "); Serial.println(clipUrl);
            audioPlaylist.erase(audioPlaylist.begin()); 
        }
    }
    vTaskDelay(pdMS_TO_TICKS(1)); 
  }
}

void drawBootScreen(String msg) {
  lv_obj_t * lbl = lv_label_create(ui_screen);
  lv_label_set_text(lbl, "ATAB SMARTWATCH");
  lv_obj_set_style_text_font(lbl, &lv_font_montserrat_20, 0);
  lv_obj_align(lbl, LV_ALIGN_CENTER, 0, -20);
  lv_obj_t * sub = lv_label_create(ui_screen);
  lv_label_set_text(sub, msg.c_str());
  lv_obj_align(sub, LV_ALIGN_CENTER, 0, 20);
}

void drawValidatingScreen() {
  lv_obj_set_style_bg_color(ui_screen, lv_color_hex(0x000000), 0); 
  lv_obj_t * lbl = lv_label_create(ui_screen);
  lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFF00), 0); 
  lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0); 
  lv_label_set_text(lbl, "Validating Device ID...");
  lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
  Serial.println("🖥️ Screen: VALIDATING");
}

void drawErrorScreen() {
  lv_obj_set_style_bg_color(ui_screen, lv_color_hex(0x000000), 0); 
  lv_obj_t * lbl = lv_label_create(ui_screen);
  lv_obj_set_style_text_color(lbl, lv_color_hex(0xFF0000), 0); 
  lv_obj_set_style_text_font(lbl, &lv_font_montserrat_16, 0); 
  lv_label_set_text(lbl, "Wrong ID Entered!");
  lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
  Serial.println("🖥️ Screen: ERROR");
}

void drawUnassignedScreen() {
  lv_obj_set_style_bg_color(ui_screen, lv_color_hex(0x000000), 0); 
  lv_obj_t * lbl = lv_label_create(ui_screen);
  lv_obj_set_style_text_color(lbl, lv_color_hex(0xFFFF00), 0); 
  lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0); 
  lv_label_set_text(lbl, "DEVICE NOT ASSIGNED\n\nType ID in Serial:\nATAB-000...0001,ta");
  lv_obj_set_style_text_align(lbl, LV_TEXT_ALIGN_CENTER, 0);
  lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
  Serial.println("🖥️ Screen: UNASSIGNED");
}

void drawDashboard() {
  lv_obj_set_style_bg_color(ui_screen, lv_color_hex(0x000000), 0);
  String flightNum = preferences.getString("pFlight", "AI-805");
  String rawBoarding = preferences.getString("pBoard", "12:30");
  String pName = preferences.getString("pName", "Passenger");
  String boardingTime = rawBoarding;
  if (rawBoarding.indexOf('T') != -1) {
    int tPos = rawBoarding.indexOf('T');
    boardingTime = rawBoarding.substring(tPos + 1, tPos + 6);
  }
  digitalWrite(VIBRATOR_PIN, LOW); 
  drawWiFiSymbol(-65, -80);
  drawBatterySymbol(25, -80);
  ui_time_lbl = lv_label_create(ui_screen);
  lv_obj_set_style_text_color(ui_time_lbl, lv_color_hex(0xFFFFFF), 0);
  lv_obj_set_style_text_font(ui_time_lbl, &lv_font_montserrat_16, 0); 
  lv_obj_align(ui_time_lbl, LV_ALIGN_CENTER, 0, -35); 
  updateClock(true);
  lv_obj_t * bCont = lv_obj_create(ui_screen);
  lv_obj_set_size(bCont, 220, 25);
  lv_obj_align(bCont, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_opa(bCont, 0, 0);
  lv_obj_set_style_border_width(bCont, 0, 0);
  lv_obj_set_flex_flow(bCont, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(bCont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_t * bPre = lv_label_create(bCont);
  lv_obj_set_style_text_color(bPre, lv_color_hex(0x00FFFF), 0);
  String pLang = preferences.getString("pLang", "en");
  String bPrefix = (pLang == "ta") ? "ஏறுதல்: " : (pLang == "hi" ? "बोर्डिंग: " : "Boarding: ");
  if(pLang == "ta" && font_tamil) lv_obj_set_style_text_font(bPre, font_tamil, 0);
  else if(pLang == "hi" && font_hindi) lv_obj_set_style_text_font(bPre, font_hindi, 0);
  else lv_obj_set_style_text_font(bPre, &lv_font_montserrat_14, 0);
  lv_label_set_text(bPre, bPrefix.c_str());
  lv_obj_t * bVal = lv_label_create(bCont);
  lv_obj_set_style_text_color(bVal, lv_color_hex(0x00FFFF), 0);
  lv_obj_set_style_text_font(bVal, &lv_font_montserrat_14, 0); 
  lv_label_set_text(bVal, boardingTime.c_str());
  lv_obj_t * fLbl = lv_label_create(ui_screen);
  lv_obj_set_style_text_color(fLbl, lv_color_hex(0xFFFF00), 0);
  lv_obj_set_style_text_font(fLbl, &lv_font_montserrat_14, 0);
  lv_label_set_text(fLbl, flightNum.c_str());
  lv_obj_align(fLbl, LV_ALIGN_CENTER, 0, 45);
  lv_obj_t * nameCont = lv_obj_create(ui_screen);
  lv_obj_set_size(nameCont, 220, 25);
  lv_obj_align(nameCont, LV_ALIGN_CENTER, 0, 75);
  lv_obj_set_style_bg_opa(nameCont, 0, 0);
  lv_obj_set_style_border_width(nameCont, 0, 0);
  lv_obj_set_flex_flow(nameCont, LV_FLEX_FLOW_ROW);
  lv_obj_set_flex_align(nameCont, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
  lv_obj_t * nameLbl = lv_label_create(nameCont);
  if(font_tamil && containsTamil(pName.c_str())) lv_obj_set_style_text_font(nameLbl, font_tamil, 0);
  else if(font_hindi && containsHindi(pName.c_str())) lv_obj_set_style_text_font(nameLbl, font_hindi, 0);
  else lv_obj_set_style_text_font(nameLbl, &lv_font_montserrat_14, 0);
  lv_label_set_text(nameLbl, pName.c_str());
  lv_obj_set_style_text_color(nameLbl, lv_color_hex(0xFFFFFF), 0);
}

void drawBatterySymbol(int x, int y) {
    int percentage = preferences.getInt("pBatt", 85);
    lv_obj_t * obj = lv_obj_create(ui_screen);
    lv_obj_set_size(obj, 20, 10);
    lv_obj_align(obj, LV_ALIGN_CENTER, x, y);
    lv_obj_set_style_border_width(obj, 1, 0);
    lv_obj_set_style_pad_all(obj, 1, 0);
    lv_obj_set_style_bg_opa(obj, 0, 0);
    lv_obj_t * bar = lv_bar_create(obj);
    lv_obj_set_size(bar, 16, 6);
    lv_bar_set_value(bar, percentage, LV_ANIM_OFF);
    lv_obj_set_style_bg_color(bar, lv_color_hex(0x00FF00), LV_PART_INDICATOR);
    lv_obj_align(bar, LV_ALIGN_CENTER, 0, 0);
    lv_obj_t * val = lv_label_create(ui_screen);
    lv_obj_set_style_text_color(val, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(val, &lv_font_montserrat_12, 0);
    lv_label_set_text_fmt(val, "%d%%", percentage);
    lv_obj_align_to(val, obj, LV_ALIGN_OUT_RIGHT_MID, 4, 0);
}

void drawWiFiSymbol(int x, int y) {
    int rssi = preferences.getInt("pWifi", -45);
    int bars = (rssi > -60) ? 3 : (rssi > -80) ? 2 : (rssi > -90) ? 1 : 0;
    lv_obj_t * cont = lv_obj_create(ui_screen);
    lv_obj_set_size(cont, 18, 18);
    lv_obj_align(cont, LV_ALIGN_CENTER, x, y);
    lv_obj_set_style_bg_opa(cont, 0, 0);
    lv_obj_set_style_border_width(cont, 0, 0);
    for(int i=0; i<3; i++) {
        lv_obj_t * arc = lv_arc_create(cont);
        lv_obj_set_size(arc, 6 + (i*5), 6 + (i*5));
        lv_arc_set_angles(arc, 225, 315);
        lv_arc_set_bg_angles(arc, 225, 315);
        lv_obj_align(arc, LV_ALIGN_CENTER, 0, 3 - (i*2));
        lv_obj_set_style_arc_width(arc, 2, 0);
        lv_obj_remove_style(arc, NULL, LV_PART_KNOB);
        uint32_t color = (i < bars) ? 0xFFFFFF : 0x404040;
        lv_obj_set_style_arc_color(arc, lv_color_hex(color), 0);
    }
    lv_obj_t * val = lv_label_create(ui_screen);
    lv_obj_set_style_text_color(val, lv_color_hex(0xFFFFFF), 0);
    lv_obj_set_style_text_font(val, &lv_font_montserrat_12, 0);
    lv_label_set_text_fmt(val, "%d dBm", rssi);
    lv_obj_align_to(val, cont, LV_ALIGN_OUT_RIGHT_MID, 4, 0);
}

void drawSOS() {
  lv_obj_set_style_bg_color(ui_screen, lv_color_hex(0xFF0000), 0);
  lv_obj_t * main = lv_label_create(ui_screen);
  lv_obj_set_style_text_font(main, &lv_font_montserrat_36, 0);
  lv_label_set_text(main, "SOS");
  lv_obj_align(main, LV_ALIGN_CENTER, 0, -45);
  lv_obj_t * lbl = lv_label_create(ui_screen);
  String pLang = preferences.getString("pLang", "en");
  String sosText = get_text("sos_alert", pLang);
  if(pLang == "ta" && font_tamil) lv_obj_set_style_text_font(lbl, font_tamil, 0);
  else if(pLang == "hi" && font_hindi) lv_obj_set_style_text_font(lbl, font_hindi, 0);
  else lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
  lv_label_set_text(lbl, sosText.c_str());
  lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 15);
}

void drawSOSReply() {
  lv_obj_set_style_bg_color(ui_screen, lv_color_hex(0x00FF00), 0);
  lv_obj_t * lbl = lv_label_create(ui_screen);
  String pLang = preferences.getString("pLang", "en");
  String replyText = get_text("help_coming", pLang);
  if(pLang == "ta" && font_tamil) lv_obj_set_style_text_font(lbl, font_tamil, 0);
  else if(pLang == "hi" && font_hindi) lv_obj_set_style_text_font(lbl, font_hindi, 0);
  else lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
  lv_label_set_text(lbl, replyText.c_str());
  lv_obj_align(lbl, LV_ALIGN_CENTER, 0, 0);
}

void updateClock(bool force) {
  struct tm ti; if(!getLocalTime(&ti)) return;
  char buf[9]; strftime(buf, 9, "%H:%M:%S", &ti);
  if (ui_time_lbl) lv_label_set_text(ui_time_lbl, buf);
}

void drawMessageUI() {
  lv_obj_set_style_bg_color(ui_screen, lv_color_hex(0x000000), 0);
  ui_msg_cont = lv_obj_create(ui_screen);
  lv_obj_set_size(ui_msg_cont, 200, 200);
  lv_obj_align(ui_msg_cont, LV_ALIGN_CENTER, 0, 0);
  lv_obj_set_style_bg_color(ui_msg_cont, lv_color_hex(0x000000), 0);
  lv_obj_set_style_border_width(ui_msg_cont, 0, 0);
  lv_obj_set_scrollbar_mode(ui_msg_cont, LV_SCROLLBAR_MODE_OFF);
  lv_obj_set_style_radius(ui_msg_cont, 0, 0);
  lv_obj_set_style_pad_all(ui_msg_cont, 0, 0); 
  lv_obj_clear_flag(ui_msg_cont, LV_OBJ_FLAG_SCROLLABLE);    
  lv_obj_t * title_lbl = lv_label_create(ui_msg_cont);
  lv_obj_set_width(title_lbl, 160); 
  lv_obj_set_style_text_align(title_lbl, LV_TEXT_ALIGN_CENTER, 0);  
  lv_obj_set_style_text_color(title_lbl, lv_color_hex(0xFFFF00), 0); 
  lv_obj_set_style_text_font(title_lbl, &lv_font_montserrat_14, 0);
  if(font_tamil && containsTamil(msgTitle.c_str())){
    lv_obj_set_style_text_font(title_lbl, font_tamil, 0);
    lv_obj_set_style_text_line_space(title_lbl, 4, 0);   
  } else if(font_hindi && containsHindi(msgTitle.c_str())){
    lv_obj_set_style_text_font(title_lbl, font_hindi, 0);
    lv_obj_set_style_text_line_space(title_lbl, 4, 0);   
  } 
  lv_label_set_long_mode(title_lbl, LV_LABEL_LONG_WRAP); 
  lv_label_set_text(title_lbl, msgTitle.c_str());
  lv_obj_align(title_lbl, LV_ALIGN_TOP_MID, 0, 8);
  String content = msgContent;
  content.replace("{passenger}", preferences.getString("pName", "Passenger"));
  String varToInject = (msgValue.length() > 0) ? msgValue : preferences.getString("pFlight", "AI-805");
  const char* tags[] = {"{flight}", "{gate}", "{delay}", "{carousel}"};
  String pre = content, target = "", post = "";
  for(auto tag : tags) {
      int idx = content.indexOf(tag);
      if(idx != -1) {
          pre = content.substring(0, idx); target = varToInject; post = content.substring(idx + strlen(tag));
          break;
      }
  }
  ui_msg_scroll = lv_obj_create(ui_msg_cont);   
  lv_obj_set_size(ui_msg_scroll, 178, 128);     
  lv_obj_align_to(ui_msg_scroll, title_lbl, LV_ALIGN_OUT_BOTTOM_MID, 0, 8); 
  lv_obj_set_style_bg_opa(ui_msg_scroll, 0, 0);
  lv_obj_set_style_border_width(ui_msg_scroll, 0, 0);
  lv_obj_set_style_pad_all(ui_msg_scroll, 4, 0);      
  lv_obj_set_scroll_dir(ui_msg_scroll, LV_DIR_VER);   
  lv_obj_set_scrollbar_mode(ui_msg_scroll, LV_SCROLLBAR_MODE_AUTO);
  lv_obj_t * flow = lv_obj_create(ui_msg_scroll);   
  lv_obj_set_width(flow, LV_PCT(100));              
  lv_obj_set_style_bg_opa(flow, 0, 0);              
  lv_obj_set_style_border_width(flow, 0, 0);        
  lv_obj_set_style_pad_all(flow, 0, 0);             
  lv_obj_set_flex_flow(flow, LV_FLEX_FLOW_ROW_WRAP); 
  lv_obj_set_flex_align(flow, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_START); 
  lv_obj_align(flow, LV_ALIGN_TOP_LEFT, 0, 0);      
  auto addPart = [&](String s, bool isTamil) {
      if(s.length() == 0) return;
      lv_obj_t * l = lv_label_create(flow);   
      lv_obj_set_width(l, 170); 
      lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_LEFT, 0); 
      lv_obj_set_style_text_color(l, lv_color_hex(0xFFFFFF), 0);
      lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP); 
      if(isTamil && font_tamil) {
          lv_obj_set_style_text_font(l, font_tamil, 0);
          lv_obj_set_style_text_line_space(l, 4, 0);
      } else if(containsHindi(s.c_str()) && font_hindi) {
          lv_obj_set_style_text_font(l, font_hindi, 0);
          lv_obj_set_style_text_line_space(l, 4, 0);
      } else {
          lv_obj_set_style_text_font(l, &lv_font_montserrat_12, 0);
          lv_obj_set_style_text_line_space(l, 2, 0); 
      }
      lv_label_set_text(l, s.c_str());
  };
  addPart(pre, containsTamil(pre.c_str()));
  addPart(target, false); 
  addPart(post, containsTamil(post.c_str()));
}

void fetchPassengerDetails(String id) {
  HTTPClient http; http.begin(serverBaseUrl + "/passengers/" + id);
  if (http.GET() == 200) {
    DynamicJsonDocument doc(2048); deserializeJson(doc, http.getString());
    preferences.putString("pName", doc["passenger"]["first_name"].as<String>());
    preferences.putString("pLang", doc["passenger"]["preferred_language"] | "en");
    if (doc["devices"].size() > 0) {
        preferences.putInt("pBatt", doc["devices"][0]["battery_level"] | 85);
        preferences.putInt("pWifi", doc["devices"][0]["signal_strength"] | -45);
        preferences.putString("pFlight", doc["devices"][0]["flight_id"]["flight_number"] | "AI-805");
        preferences.putString("pBoard", doc["devices"][0]["flight_id"]["boarding_time"] | "12:30");
    }
    xSemaphoreTake(stateMutex, portMAX_DELAY); needsRefresh = true; xSemaphoreGive(stateMutex);
  }
  http.end();
}

void checkNotifications(String id) {
  HTTPClient http;
  http.begin(serverBaseUrl + "/devices/" + id + "/notifications?limit=1&direction=outbound");
  
  int httpCode = http.GET(); // Capture code once to prevent duplicate requests
  
  if (httpCode == 200) {
    DynamicJsonDocument doc(2048); deserializeJson(doc, http.getString());
    JsonArray notifs = doc["notifications"];
    voiceEnabled = true;
    for (JsonObject n : notifs) {
      String newId = n["id"].as<String>();
      if (newId != lastProcessedNotifId) {
        Serial.print("🔔 NEW NOTIFICATION RECEIVED: "); Serial.println(newId);
        // JUMP PREVENTION: If we are already showing this message body, don't redraw
        // This stops the UI from "jumping" during scrolling if a re-send happens
        String content = n["message"].as<String>();
        xSemaphoreTake(stateMutex, portMAX_DELAY);
        if (msgContent == content && currentScreen == MESSAGE) {
            lastProcessedNotifId = newId; xSemaphoreGive(stateMutex);
            continue; 
        }
        xSemaphoreGive(stateMutex);
        String type = n["type"] | "unknown";
        String val = n["value"] | "";
        if (voiceEnabled) handleVoiceTrigger(type, val);
        String titleStr = n["title"].as<String>();
        String msgStr = n["message"].as<String>();
        String pLang = preferences.getString("pLang", "en");
        if (pLang == "ta") {
            if (type == "boarding_call") { titleStr = "ஏறுதல் தொடங்கியது"; msgStr = "உங்கள் விமானம் இப்போது வாயில் {gate}-ல் ஏறுதல் தொடங்குகிறது"; }
            else if (type == "gate_change") { titleStr = "வாயில் மாற்றம்"; msgStr = "உங்கள் விமான வாயில் {gate}-க்கு மாற்றப்பட்டுள்ளது"; }
            else if (type == "delay_announcement") { titleStr = "விமானம் தாமதம்"; msgStr = "உங்கள் விமானம் {delay} நிமிடங்கள் தாமதமானது"; }
            else if (type == "baggage_claim") { titleStr = "உடைமைகள் சேகரிப்பு"; msgStr = "விமானம் {flight}-க்கான உடைமைகள் சேகரிப்பு"; }
            else if (type == "final_call") { titleStr = "இறுதி அழைப்பு"; msgStr = "இது உங்கள் விமானத்திற்கான இறுதி அழைப்பு"; }
            else if (type == "service_request") { titleStr = "விமான சேவை"; msgStr = "உணவு சேவை விரைவில் தொடங்கும்"; } 
            else if (type == "general_announcement") { titleStr = "வரவேற்பு"; msgStr = "உங்கள் விமானத்திற்கு வரவேற்கிறோம்"; }
        } else if (pLang == "hi") {
            if (type == "boarding_call") { titleStr = "बोर्डिंग शुरू"; msgStr = "आपकी उड़ान अब गेट {gate} पर बोर्डिंग हो रही है"; }
            else if (type == "gate_change") { titleStr = "गेट परिवर्तन"; msgStr = "आपकी उड़ान का गेट बदलकर {gate} कर दिया गया है"; }
            else if (type == "delay_announcement") { titleStr = "उड़ान में देरी"; msgStr = "आपकी उड़ान में {delay} मिनट की देरी है"; } 
            else if (type == "baggage_claim") { titleStr = "सामान का दावा"; msgStr = "उड़ान {flight} के लिए सामान का दावा शुरू हो गया है"; }
            else if (type == "final_call") { titleStr = "अंतिम कॉल"; msgStr = "यह आपकी उड़ान के लिए अंतिम कॉल है"; }
            else if (type == "service_request") { titleStr = "इन-फ़्लाइट सेवा"; msgStr = "भोजन सेवा जल्द ही शुरू होगी"; }
            else if (type == "general_announcement") { titleStr = "स्वागत हे"; msgStr = "आपकी उड़ान में आपका स्वागत है"; }     
        }
        xSemaphoreTake(stateMutex, portMAX_DELAY);
        lastProcessedNotifId = newId; msgId = newId; msgTitle = titleStr; msgContent = msgStr; msgValue = val; 
        currentScreen = MESSAGE; needsRefresh = true;
        digitalWrite(VIBRATOR_PIN, HIGH); 
        if (n["audio_url"]) audioUrlToPlay = n["audio_url"].as<String>();
        xSemaphoreGive(stateMutex); 
        break;
      }
    }
  } else if (httpCode == 404) {
    Serial.println("\n⚠️ WARNING: SERVER SEVERED LINK (404 NOT FOUND)");
    Serial.println("Watch has been deleted by Dashboard Admin.");
    Serial.println("Initiating Auto-Wipe of Local Flash memory to protect passenger privacy...");
    clearDeviceData(); // Instantly wipes Flash & goes back to UNASSIGNED screen
  } else {
    Serial.print("❌ Failed to check notifications. HTTP code: "); Serial.println(httpCode);
  }
  http.end();
}

void acknowledgeNotification(String deviceId, String notificationId) {
  Serial.print("⬆️ Acknowledging notification: "); Serial.println(notificationId);
  HTTPClient http; 
  // FIX: Using standardized '/ack' endpoint as defined in the server route
  http.begin(serverBaseUrl + "/devices/" + deviceId + "/notifications/" + notificationId + "/ack");
  int code = http.POST("{\"user_action\":\"viewed\"}");
  http.end();
  Serial.print("✅ Notification ACK response code: "); Serial.println(code);
}

void clearDeviceData() {
  Serial.println("🗑️ ERASING ALL FLASH DATA (LOCAL & SERVER)...");
  if (currentDeviceId.length() > 0) {
      Serial.print("🌐 Requesting Server Wipe for: "); Serial.println(currentDeviceId);
      HTTPClient http;
      http.begin(serverBaseUrl + "/devices/" + currentDeviceId);
      int code = http.sendRequest("DELETE"); 
      http.end();
      Serial.print("✅ Server Wipe Status: "); Serial.println(code);
  }
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  currentDeviceId = ""; lastProcessedNotifId = ""; preferences.clear();
  currentScreen = UNASSIGNED; needsRefresh = true;
  xSemaphoreGive(stateMutex);
}

bool containsTamil(const char* text) {
    if (!text) return false;
    unsigned char* p = (unsigned char*)text;
    while (*p) {
        if (*p == 0xE0) { if (*(p+1) == 0xAE || *(p+1) == 0xAF) return true; }
        p++;
    }
    return false;
}

bool containsHindi(const char* text) {
    if (!text) return false;
    unsigned char* p = (unsigned char*)text;
    while (*p) {
        if (*p == 0xE0) { if (*(p+1) == 0xA4 || *(p+1) == 0xA5) return true; }
        p++;
    }
    return false;
}

void handleVoiceTrigger(String type, String val) {
    if(!voiceEnabled) return;
    String lang = preferences.getString("pLang", "en");
    String server = "http://10.179.26.102:8000/assets/audio/";
    String base = server + lang + "/"; String common = server + "common/";
    audioPlaylist.clear();
    auto clean = [](String s) { String res = s; res.replace("-", ""); res.replace(" ", ""); return res; };
    if(type == "boarding_call") {
        audioPlaylist.push_back(base + "m_boarding_pre.mp3");
        audioPlaylist.push_back(common + "gates/" + clean((val.length() > 0) ? val : preferences.getString("pGate", "A5")) + ".mp3");
        if(lang == "ta"||lang=="hi") audioPlaylist.push_back(base + "m_boarding_post.mp3");
    } else if(type == "gate_change") {
        audioPlaylist.push_back(base + "m_gate_pre.mp3");
        audioPlaylist.push_back(common + "gates/" + clean(val) + ".mp3"); 
        if(lang == "ta"||lang=="hi") audioPlaylist.push_back(base + "m_gate_post.mp3");
    } else if(type == "delay_announcement") {
        audioPlaylist.push_back(base + "m_delay_pre.mp3");
        if(val.length() > 0) audioPlaylist.push_back(base + "numbers/" + clean(val) + ".mp3");
        audioPlaylist.push_back(base + "m_delay_post.mp3");
    } else if(type == "baggage_claim") {
        audioPlaylist.push_back(base + "m_baggage_pre.mp3");
        audioPlaylist.push_back(common + "flights/" + clean((val.length() > 0) ? val : preferences.getString("pFlight", "AI805")) + ".mp3");
        if(lang == "ta"||lang=="hi") audioPlaylist.push_back(base + "m_baggage_post.mp3");
    } else if(type == "final_call") { audioPlaylist.push_back(base + "m_final.mp3"); }
    else if(type == "service_request") { audioPlaylist.push_back(base + "m_service.mp3"); }
    else if(type == "general_announcement") { audioPlaylist.push_back(base + "m_welcome.mp3"); }
    else if(type == "emergency_alert") { audioPlaylist.push_back(base + "m_sos.mp3"); }
}

void setup() {
  Serial.begin(115200);
  pinMode(SOS_BUTTON_PIN, INPUT_PULLUP); pinMode(JOY_SW_PIN, INPUT_PULLUP); pinMode(VIBRATOR_PIN, OUTPUT);
  vTaskDelay(pdMS_TO_TICKS(1000));// Boot stabilization

  Serial.println("\n\n************************************");
  Serial.println("*    ATAB PROFESSIONAL SMARTWATCH    *");
  Serial.println("*    - Port Check: Use UART Bridge -   *");
  Serial.println("************************************");

  // --- CONFIGURATION RECOVERY ---
  Wire.begin(I2C_SDA, I2C_SCL); stateMutex = xSemaphoreCreateMutex();
  preferences.begin("atab-watch", false);
    // --- CRITICAL: Mount the 12MB Industrial Partition ---
  if(!LittleFS.begin(true, "/LittleFS", 10, "spiffs")) {
      Serial.println("❌ LittleFS MOUNT FAILED (Custom Partition missing?)"); 
  } else {
      Serial.println("✅ LittleFS MOUNT SUCCESS!");
  }
  
  currentDeviceId = preferences.getString("deviceId", "");
  Serial.print("💾 Loaded Device ID: "); Serial.println(currentDeviceId.length() > 0 ? currentDeviceId : "NONE");

  currentScreen = (currentDeviceId.length() > 0) ? DASHBOARD : UNASSIGNED;
  Serial.print("🖥️ Initial screen state: "); Serial.println(currentScreen == DASHBOARD ? "DASHBOARD" : "UNASSIGNED");

  xTaskCreatePinnedToCore(taskUI, "UITask", 8192, NULL, 3, &hUI, 1);
  xTaskCreatePinnedToCore(taskConnectivity, "ConnTask", 8192, NULL, 1, &hConnectivity, 0);
  xTaskCreatePinnedToCore(taskSystemMonitor, "SysMonTask", 4096, NULL, 1, &hSystemMonitor, 0);
  xTaskCreatePinnedToCore(taskSecurity, "SecTask", 4096, NULL, 2, &hSecurity, 0);
  xTaskCreatePinnedToCore(taskAudio, "AudioTask", 16384, NULL, 4, &hAudio, 1);
  Serial.println("✅ All FreeRTOS tasks created.");
}

void loop() { vTaskDelete(NULL); }

bool registerDevice(String id, String lang) {

  HTTPClient http; http.begin(serverBaseUrl + "/devices/register");
  http.addHeader("Content-Type", "application/json");
  String payload = "{\"device_id\":\"" + id + "\", \"status\":\"active\"";
  if (lang.length() > 0) payload += ", \"preferred_language\":\"" + lang + "\"";
  payload += "}"; 
  int code = http.POST(payload);
  bool success = false;
  if (code == 201 || code == 200) {
    Serial.print("⬆️ Registering device with server. ID: "); Serial.print(id); Serial.print(", Lang: "); Serial.println(lang);
    DynamicJsonDocument doc(4096); deserializeJson(doc, http.getString());
    if (doc.containsKey("passenger")) {
      preferences.putString("pName", doc["passenger"]["first_name"].as<String>() + " " + doc["passenger"]["last_name"].as<String>());
      voiceEnabled = true;
    }
    if (doc.containsKey("flight")) {
      preferences.putString("pFlight", doc["flight"]["flight_number"].as<String>());
      preferences.putString("pBoard", doc["flight"]["boarding_time"].as<String>());
      preferences.putString("pGate", doc["flight"]["gate"].as<String>());
    }
    success = true;
    Serial.println("✅ Device Linked & Data Synced.");
  }
  http.end();
  return success;
}