/*
  xdrv_110_galoped.ino - Galoped support library

  https://github.com/petrows/smarthome-galoped-dekad

  Copyright (C) 2026 by Petr Golovachev <petro@petro.ws>

  This program is free software: you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation, either version 3 of the License, or
  (at your option) any later version.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program.  If not, see <http://www.gnu.org/licenses/>.
*/

/*
  Main function(s) implementation
*/

#ifdef USE_GALOPED

#include "IniFile.h"

#define WEB_HANDLE_GALOPED "galoped"

#define GALOPED_INFO_MAX_LINE 32
#define GALOPED_INFO_NUM_FIELDS 5

#define WEB_HANDLE_GALOPED_CFG "galopcfg"

#define TABLE_INFO_ROW_START "<tr><th>"
#define TABLE_INFO_ROW_MID "</th><td>"
#define TABLE_INFO_ROW_END "</td></tr>"

// RGB LED modes
#define GALOPED_RGB_STATIC      0  // Static (fixed color)
#define GALOPED_RGB_DYNAMIC     1  // Dynamic: green-yellow-red follows Gauge1
#define GALOPED_RGB_GRADIENT    2  // Static gradient: green-yellow-red always
#define GALOPED_RGB_MODE_MAX    2

#define GALOPED_SETTINGS_FILE "/galoped-settings.ini"

struct GalopedSettings {
  uint8_t  rgb_mode;
};

static GalopedSettings galoped_settings;
static uint32_t galoped_settings_crc;

// Device indicator mode
#define GALOPED_DISPLAY_NONE  0 // No automation, just indicator
#define GALOPED_DISPLAY_CO2   1 // Display CO2 level
#define GALOPED_DISPLAY_3DP_TP   2 // Display 3D printer biaxial (Temp+Progress)
#define GALOPED_DISPLAY_3DP_P    3 // Display 3D printer monoaxial (Progress)
#define GALOPED_DISPLAY_3DP_PP   4 // Display 3D printer biaxial (Progress+Progress)


/*********************************************************************************************\
 * Driver Settings load and save
\*********************************************************************************************/

static void GalopedSettingsDefault(void) {
  memset(&galoped_settings, 0x00, sizeof(galoped_settings));
  galoped_settings.rgb_mode = GALOPED_RGB_STATIC;
}

/*
  Settings stored as INI file on LittleFS:
    /galoped_settings.ini

  Format:
    [settings]
    rgb_mode=0
*/

static void GalopedSettingsLoad(bool erase) {
  GalopedSettingsDefault();

#ifdef USE_UFILESYS
  if (erase) {
    LittleFS.remove(GALOPED_SETTINGS_FILE);
    AddLog(LOG_LEVEL_INFO, PSTR("GAL: Settings erased"));
    return;
  }

  File file = LittleFS.open(GALOPED_SETTINGS_FILE, "r");
  if (!file) {
    AddLog(LOG_LEVEL_DEBUG, PSTR("GAL: Settings file not found, using defaults"));
    return;
  }

  IniFile ini(file);
  int32_t val;

  if (ini.getValueInt("settings", "rgb_mode", val)) {
    galoped_settings.rgb_mode = val;
  }

  file.close();

  uint32_t galoped_settings_crc = GetCfgCrc32((uint8_t*)&galoped_settings, sizeof(galoped_settings));

  AddLog(LOG_LEVEL_INFO, PSTR("GAL: Settings loaded, rgb_mode=%d, crc=%d"),
    galoped_settings.rgb_mode,
    galoped_settings_crc
  );
#endif  // USE_UFILESYS
}

static void GalopedSettingsSave(void) {
  // Called from FUNC_SAVE_SETTINGS every SaveData second and at restart
  uint32_t crc32 = GetCfgCrc32((uint8_t*)&galoped_settings, sizeof(galoped_settings));

#ifdef USE_UFILESYS
  // Keep flash untouched, if no changes
  if (galoped_settings_crc != crc32) {
    String ini;
    ini += "[settings]\n";
    ini += "rgb_mode=";  ini += galoped_settings.rgb_mode;  ini += "\n";
    File file = LittleFS.open(GALOPED_SETTINGS_FILE, "w");
    if (file) {
      file.print(ini);
      file.close();
      AddLog(LOG_LEVEL_DEBUG, PSTR("GAL: Settings saved"));
    } else {
      AddLog(LOG_LEVEL_ERROR, PSTR("GAL: Settings save failed"));
    }
  }
#endif  // USE_UFILESYS
  galoped_settings_crc = crc32;
}

static bool GalopedSettingsRestore(void) {
  // INI-based settings don't use binary restore
  return false;
}

struct GalopedInfo {
  char serial[GALOPED_INFO_MAX_LINE];
  char display[GALOPED_INFO_MAX_LINE];
  char color[GALOPED_INFO_MAX_LINE];
  char backlight[GALOPED_INFO_MAX_LINE];
  char assembled[GALOPED_INFO_MAX_LINE];
  char personal[GALOPED_INFO_MAX_LINE];
  char mac[GALOPED_INFO_MAX_LINE];
  uint8_t display_mode;
  bool loaded;
  bool valid;
  bool mac_match;
};

static GalopedInfo galoped_info = { "", "", "", "", "", "", "", GALOPED_DISPLAY_NONE, false, false, false };

struct GalopedGauge {
  bool set; // Configured?
  char name[16];
  char unit[8];
  int32_t value; // Last command set
  int32_t min; // Scale value start (in units)
  int32_t max; // Scale value stop (in units)
  float steps_per_unit;
  float steps_dead_zone; // Scale dead zone in steps
  uint16_t deg; // Scale size in degrees
  uint16_t deg_dead_zone; // Scale dead zone in degrees
};

#define GALOPED_GAUGES_NUM 2

// Gauges config
static GalopedGauge galoped_gauges[GALOPED_GAUGES_NUM];

// Common buffer
static char galoped_buf[128];
size_t galoped_buf_size = sizeof(galoped_buf)/sizeof(galoped_buf[0]);

// Read the information file and verify signature
static void GalopedReadInfoFile(void) {
  galoped_info.loaded = false;
  galoped_info.valid = false;

  // Common buffer
  char buf[32];
  size_t buf_size = sizeof(buf)/sizeof(buf[0]);

  GalopedVerifyRsaFileSignature("/galoped.ini", "/galoped.sig");

  File ini_file = LittleFS.open("/galoped.ini", "r");
  if (!ini_file) {
    AddLog(LOG_LEVEL_INFO, PSTR("GAL: Info file read error"));
    return;
  }
  IniFile ini(ini_file);
  ini.getValueStr("galoped", "serial", galoped_info.serial, GALOPED_INFO_MAX_LINE);
  ini.getValueStr("galoped", "display", galoped_info.display, GALOPED_INFO_MAX_LINE);
  ini.getValueStr("galoped", "color", galoped_info.color, GALOPED_INFO_MAX_LINE);
  ini.getValueStr("galoped", "backlight", galoped_info.backlight, GALOPED_INFO_MAX_LINE);
  ini.getValueStr("galoped", "assembled", galoped_info.assembled, GALOPED_INFO_MAX_LINE);
  ini.getValueStr("galoped", "personal", galoped_info.personal, GALOPED_INFO_MAX_LINE);
  ini.getValueStr("galoped", "mac", galoped_info.mac, GALOPED_INFO_MAX_LINE);

  bzero(buf, buf_size);
  ini.getValueStr("galoped", "model", buf, buf_size);
  AddLog(LOG_LEVEL_INFO, PSTR("GAL: Model %s"), buf);
  if (strcmp(buf, "co2") == 0) {
    // Standart Galoped CO2 meter
    AddLog(LOG_LEVEL_INFO, PSTR("GAL: Device mode: CO2"));
    galoped_info.display_mode = GALOPED_DISPLAY_CO2;
    PrinterSetMaxCount(0); // This device do not have 3D Printer option
  }
  if (strcmp(buf, "3dp_tp") == 0) {
    // Standart Galoped CO2 meter
    AddLog(LOG_LEVEL_INFO, PSTR("GAL: Device mode: 3D Printer (Temperature + Progress)"));
    galoped_info.display_mode = GALOPED_DISPLAY_3DP_TP;
    PrinterSetMaxCount(1);
  }
  if (strcmp(buf, "3dp_p") == 0) {
    // Standart Galoped CO2 meter
    AddLog(LOG_LEVEL_INFO, PSTR("GAL: Device mode: 3D Printer (Progress)"));
    galoped_info.display_mode = GALOPED_DISPLAY_3DP_P;
    PrinterSetMaxCount(1);
  }
  if (strcmp(buf, "3dp_pp") == 0) {
    // Standart Galoped CO2 meter
    AddLog(LOG_LEVEL_INFO, PSTR("GAL: Device mode: 3D Printer (Progress + Progress)"));
    galoped_info.display_mode = GALOPED_DISPLAY_3DP_PP;
    PrinterSetMaxCount(2);
  }

  // Reset Gauges info
  bzero(galoped_gauges, sizeof(GalopedGauge) * GALOPED_GAUGES_NUM);

  // Read Gauges config
  for (int x=0; x < GALOPED_GAUGES_NUM; x++) {
    GalopedGauge * gauge = &galoped_gauges[x];
    // Prepare section name
    snprintf_P(buf, buf_size, PSTR("gauge-%d"), x+1);
    ini.getValueStr(buf, "name", gauge->name, sizeof(gauge->name)/sizeof(gauge->name[0]));
    ini.getValueStr(buf, "unit", gauge->unit, sizeof(gauge->unit)/sizeof(gauge->unit[0]));
    ini.getValueInt(buf, "min", gauge->min);
    ini.getValueInt(buf, "max", gauge->max);
    ini.getValueUInt16(buf, "deg", gauge->deg);
    ini.getValueUInt16(buf, "deg_dz", gauge->deg_dead_zone);

    // Update gauge info with some sanity checks
    if (
      gauge->deg > 0
      && gauge->min < gauge->max
      && gauge->deg > gauge->deg_dead_zone
    ) {
      gauge->set = true;
      gauge->steps_dead_zone = 12.0 * (float)gauge->deg_dead_zone;
      gauge->steps_per_unit = (12.0 * (float)(gauge->deg - gauge->deg_dead_zone)) / (float)(gauge->max - gauge->min);
      AddLog(LOG_LEVEL_INFO,
        PSTR("GAL: Drive %d (%s), %d° scale (%d°), unit %s, range %d-%d"),
        x+1, gauge->name, gauge->deg, gauge->deg_dead_zone, gauge->unit, gauge->min, gauge->max
      );
    }
  }
  ini_file.close();

  // Update config status and signature
  galoped_info.valid = galoped_sign.ok;
  galoped_info.loaded = true;

  // Check MAC address matches device
  galoped_info.mac_match = (strcasecmp(galoped_info.mac, WiFiHelper::macAddress().c_str()) == 0);

  AddLog(LOG_LEVEL_INFO, PSTR("GAL: Loaded, sn %s, sig %s, MAC %s"),
         galoped_info.serial,
         galoped_info.valid ? "valid" : "INVALID",
         galoped_info.mac_match ? "match" : "MISMATCH");
}

/*********************************************************************************************\
 * Web UI
\*********************************************************************************************/

#ifdef USE_WEBSERVER

void GalopedPage(void) {
  if (!HttpCheckPriviledgedAccess()) { return; }

  AddLog(LOG_LEVEL_DEBUG, PSTR(D_LOG_HTTP "Galoped"));

  // Re-read info file on each page load to pick up changes
  if (!galoped_info.loaded) {
    GalopedReadInfoFile();
  }

  WSContentStart_P(PSTR("Galoped"));
  WSContentSendStyle();
  WSContentSend_P(HTTP_MENU_HEAD, "Galoped info");

  // Data and sig valid?
  bool all_ok = galoped_info.valid && galoped_info.mac_match;

  WSContentSend_P(PSTR(HTTP_TABLE100));

  if (!all_ok) {
    // Information page error: display error and exit
    const char* error_msg = "Unknown error";
    if (!galoped_info.loaded) {
      error_msg = "Info read error";
    } else if (!galoped_info.mac_match) {
      error_msg = "Invalid device MAC address";
    } else if (!galoped_info.valid) {
      error_msg = "Invalid device signature";
    }
    WSContentSend_P(PSTR("<tr><td colspan=2><div style='padding:5px;text-align:center;'><b style='color:red'>Device information not available</b><br/><br/>%s</div></td></tr>"), error_msg);
  } else {
    if (strlen(galoped_info.personal)) {
      WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Built for" TABLE_INFO_ROW_MID "<b style='color:gold'>%s<b>" TABLE_INFO_ROW_END), galoped_info.personal);
      WSContentSeparatorIThin();
    }
    WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Serial number" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), galoped_info.serial);
    if (strlen(galoped_info.display)) {
      WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Display" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), galoped_info.display);
    }
    if (strlen(galoped_info.backlight)) {
      WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Backlight" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), galoped_info.backlight);
    }
    if (strlen(galoped_info.assembled)) {
      WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Assembled" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), galoped_info.assembled);
    }
    if (strlen(galoped_info.color)) {
      const char* color_style = "";
      if (strcmp(galoped_info.color, "white") == 0) {
        color_style = "color:black;background-color:white;";
      } else if (strcmp(galoped_info.color, "black") == 0) {
        color_style = "color:white;background-color:black;";
      }
      WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Color" TABLE_INFO_ROW_MID "<span style='border:1px solid #666;padding:3px;%s'>%s</div>" TABLE_INFO_ROW_END), color_style, galoped_info.color);
    }
  } // End signed block
  WSContentSeparatorIThin();
  // WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Signature" TABLE_INFO_ROW_MID "<b style='color:green;'>OK</b>" TABLE_INFO_ROW_END));
  const char * galoped_func = "None";
  switch (galoped_info.display_mode)
  {
    case GALOPED_DISPLAY_CO2:
      galoped_func = "CO2";
      break;
    case GALOPED_DISPLAY_3DP_TP:
      galoped_func = "3D Printer (T+P)";
      break;
    case GALOPED_DISPLAY_3DP_P:
      galoped_func = "3D Printer (P)";
      break;
    case GALOPED_DISPLAY_3DP_PP:
      galoped_func = "3D Printer (P+P)";
      break;
  }
  WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Function" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), galoped_func);
  WSContentSend_P(PSTR(TABLE_INFO_ROW_START "FW Version" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), GalopedFwVerion());
  WSContentSend_P(PSTR(TABLE_INFO_ROW_START "FW Board" TABLE_INFO_ROW_MID "v%d" TABLE_INFO_ROW_END), GALOPED_VERSION);
  WSContentSend_P(PSTR(TABLE_INFO_ROW_START "FW Axis" TABLE_INFO_ROW_MID "%d" TABLE_INFO_ROW_END), GALOPED_AXIS);
  const char * backlight_mode = "?";
  if (GALOPED_BACKLIGHT == GALOPED_BACKLIGHT_RGB) {
    backlight_mode = "RGB";
  }
  if (GALOPED_BACKLIGHT == GALOPED_BACKLIGHT_RETRO) {
    backlight_mode = "Retro";
  }
  WSContentSend_P(PSTR(TABLE_INFO_ROW_START "FW Backlight" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), backlight_mode);

  WSContentSend_P(PSTR(TABLE_INFO_ROW_START "Chipset" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), GetDeviceHardwareRevision().c_str());
  WSContentSend_P(PSTR(TABLE_INFO_ROW_START "FRAM" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END),
    GalopedFramInitilized() ? "Yes" : "No"
  );
  // Hardware acceleration enabled on this device?
  WSContentSend_P(PSTR(TABLE_INFO_ROW_START "RMT driver" TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END),
    VID6608_RMT ? "Yes" : "No"
  );
  WSContentSend_P(PSTR(TABLE_INFO_ROW_START D_MAC_ADDRESS TABLE_INFO_ROW_MID "%s" TABLE_INFO_ROW_END), WiFiHelper::macAddress().c_str());
  if (static_cast<uint32_t>(WiFi.localIP()) != 0) {
    WSContentSend_P(PSTR(TABLE_INFO_ROW_START D_IP_ADDRESS TABLE_INFO_ROW_MID "%_I" TABLE_INFO_ROW_END), (uint32_t)WiFi.localIP());
  }
  WSContentSeparatorIThin();
  WSContentSend_P(PSTR("</table>"));

  // Page bottom
  // Settings link:
  WSContentSend_P(PSTR("<p style='text-align:center;padding:5px;font-weight:bold;'><a href='" WEB_HANDLE_GALOPED_CFG "'>Galoped settings</a></p>"));
  // Webpage link:
  WSContentSend_P(PSTR("<p style='text-align:center;padding:5px;font-weight:bold;'><a href='https://gp.petro.ws/?mac=%s' target='_blank'>Galoped homepage</a></p>"), WiFiHelper::macAddress().c_str());
  // Return button
  WSContentSpaceButton(BUTTON_MAIN);
  WSContentStop();
}

void GalopedConfigPage(void) {
  if (!HttpCheckPriviledgedAccess()) { return; }

  AddLog(LOG_LEVEL_DEBUG, PSTR(D_LOG_HTTP "Galoped config"));

  if (Webserver->hasArg(F("save"))) {
    char tmp[8];
    WebGetArg(PSTR("rm"), tmp, sizeof(tmp));
    uint8_t mode = atoi(tmp);
    if (mode <= GALOPED_RGB_MODE_MAX) {
      galoped_settings.rgb_mode = mode;
      GalopedSettingsSave();
    }
    HandleConfiguration();
    return;
  }

  WSContentStart_P(PSTR("Galoped Configuration"));
  WSContentSendStyle();

  WSContentSend_P(PSTR("<fieldset><legend><b>&nbsp;RGB LED&nbsp;</b></legend>"));
  WSContentSend_P(PSTR("<form method='get' action='" WEB_HANDLE_GALOPED_CFG "'>"));
  WSContentSend_P(PSTR("<p><b>RGB Mode</b><br><select id='rm' name='rm'>"));
  WSContentSend_P(PSTR("<option value='%d'%s>Static</option>"), GALOPED_RGB_STATIC, (galoped_settings.rgb_mode == GALOPED_RGB_STATIC) ? " selected" : "");
  WSContentSend_P(PSTR("<option value='%d'%s>Dynamic (from value)</option>"), GALOPED_RGB_DYNAMIC, (galoped_settings.rgb_mode == GALOPED_RGB_DYNAMIC) ? " selected" : "");
  WSContentSend_P(PSTR("<option value='%d'%s>Gradient</option>"), GALOPED_RGB_GRADIENT, (galoped_settings.rgb_mode == GALOPED_RGB_GRADIENT) ? " selected" : "");
  WSContentSend_P(PSTR("</select></p>"));
  WSContentSend_P(PSTR("<br><button name='save' type='submit' class='button bgrn'>" D_SAVE "</button>"));
  WSContentSend_P(PSTR("</form></fieldset>"));

  WSContentSpaceButton(BUTTON_CONFIGURATION);
  WSContentStop();
}

/**
 * @brief Curent drives config status page
 *
 */
bool GalopedStatusWeb(void) {
  bool gauges_set = false;
  WSContentSend_PD(HTTP_TABLE100);
  for (int x=0; x < GALOPED_GAUGES_NUM; x++) {
    GalopedGauge * gauge = &galoped_gauges[x];
    if (gauge->set) {
      WSContentSend_PD(PSTR("{s}&#8599; %s {m}<b>%d</b> %s{e}"),
        gauge->name, gauge->value, gauge->unit
      );
      gauges_set = true;
    }
  }
  WSContentSeparatorIThin();
  PrinterStatusWeb();
  WSContentSend_PD(PSTR("</table>"));
  return true;
}

#endif  // USE_WEBSERVER

void GalopedInit(void) {
  // Load primary settings file and init
  GalopedReadInfoFile();

  // Restore drive position
  // FRAM chip?
  if (GalopedFramInit()) {
    // FRAM chip is on place, read saved data to restore drives
    AddLog(LOG_LEVEL_DEBUG, PSTR("GAL: Restore saved potiion from FRAM"));
    for (uint16_t x=0; x<GALOPED_GAUGES_NUM; x++) {
      uint16_t saved_pos = 0;
      uint16_t fram_addr = x * 2;
      // Read FRAM for this drive
      if (GalopedFramReadUint16(fram_addr, &saved_pos)) {
        AddLog(LOG_LEVEL_DEBUG, PSTR("GAL: Drive %d restore position from %d"), x+1, (int)saved_pos);
      }
      snprintf_P(galoped_buf, galoped_buf_size, PSTR("GaugeZero%d %d"), x+1, (int)saved_pos);
      ExecuteCommand(galoped_buf, SRC_SENSOR);
      // Reset position in FRAM (required, if new reboot will perform without gauge movement)
      GalopedFramWriteUint16(fram_addr, 0);
    }
  } else {
    // Default routine
    ExecuteCommand("GaugeZero0 50", SRC_SENSOR);
  }
}

// Returns Hue (0-360) for green→yellow→red transition
// 0.0 ratio = green (120°), 0.5 = yellow (60°), 1.0 = red (0°)
uint16_t GalopedColorGYR(float value, float min_val, float max_val) {
  float ratio = (value - min_val) / (max_val - min_val);
  if (ratio < 0.0f) ratio = 0.0f;
  if (ratio > 1.0f) ratio = 1.0f;
  return (uint16_t)(120.0f * (1.0f - ratio));
}

// Convert Hue (0-360) to RGB with given brightness (0-255)
void GalopedHueToRGB(uint16_t hue, uint8_t brightness, uint8_t *r, uint8_t *g, uint8_t *b) {
  // HSV to RGB with S=100%, V=brightness
  float h = (float)hue / 60.0f;
  float v = (float)brightness / 255.0f;
  int i = (int)h;
  float f = h - i;
  uint8_t q = (uint8_t)(brightness * (1.0f - f));
  uint8_t t = (uint8_t)(brightness * f);
  switch (i % 6) {
    case 0: *r = brightness; *g = t;          *b = 0; break;
    case 1: *r = q;          *g = brightness; *b = 0; break;
    case 2: *r = 0;          *g = brightness; *b = t; break;
    case 3: *r = 0;          *g = q;          *b = brightness; break;
    case 4: *r = t;          *g = 0;          *b = brightness; break;
    case 5: *r = brightness; *g = 0;          *b = q; break;
  }
}

// Set static green-yellow-red gradient on addressable LEDs, preserving user brightness
void GalopedSetGradient(void) {
  uint32_t num_pixels = Ws2812PixelCount();
  if (num_pixels == 0) return;

  uint8_t brightness = changeUIntScale(Settings->light_dimmer, 0, 100, 0, 255);

  // 30% solid green at the start, 30% solid red at the end, gradient in between
  uint32_t green_end = num_pixels * 30 / 100;          // first 30% = solid green
  uint32_t red_start = num_pixels - num_pixels * 30 / 100; // last 30% = solid red
  uint32_t grad_len = red_start - green_end;            // middle = gradient

  for (uint32_t i = 0; i < num_pixels; i++) {
    uint16_t hue;
    if (i < green_end) {
      hue = 120;  // solid green
    } else if (i >= red_start) {
      hue = 0;    // solid red
    } else {
      // gradient from green (120) to red (0)
      hue = (uint16_t)(120.0f * (1.0f - (float)(i - green_end) / (float)(grad_len - 1)));
    }
    uint8_t r, g, b;
    GalopedHueToRGB(hue, brightness, &r, &g, &b);
    Ws2812SetPixelColor(i, r, g, b, 0);
  }
  Ws2812ForceUpdate();
  Ws2812Show();
}

// External sensors data
// CO2
extern uint16_t senseair_co2;
uint16_t galoped_value_co2 = 0;
uint8_t galoped_bbl_status = 0xFF;
uint8_t galoped_bbl_progress = 0xFF;
int32_t galoped_bbl_temperature = -1;

// Main function to control everything
void GalopedLoop(void) {
  // In not (yet) init -> exit
  if (!galoped_info.loaded) {
    return;
  }

  // Check if Light1 is on
  bool light_on = bitRead(TasmotaGlobal.power, Light.device - 1);

  // Apply gradient when mode is active and light is on
  if (light_on && GALOPED_RGB_GRADIENT == galoped_settings.rgb_mode) {
    GalopedSetGradient();
  }

  // Custom device internal logic implementation
  // CO2 device?
  if (GALOPED_DISPLAY_CO2 == galoped_info.display_mode) {
    if (galoped_value_co2 != senseair_co2) {
      // Value changed
      AddLog(LOG_LEVEL_DEBUG, PSTR("GAL: CO2 value %d"), senseair_co2);
      galoped_value_co2 = senseair_co2;

      // Execute command
      GalopedCommandValue(1, galoped_value_co2);

      // Update Backlight color (hue only, preserving user brightness)
      if (light_on && GALOPED_RGB_DYNAMIC == galoped_settings.rgb_mode) {
        // Last values: when color stops be "green" and when full "red",
        // defined as not full scale, to ensure clear indication
        uint16_t hue = GalopedColorGYR((float)galoped_value_co2, 400, 1700);
        snprintf_P(galoped_buf, galoped_buf_size, PSTR("HSBColor %d,100"), hue);
        ExecuteCommand(galoped_buf, SRC_SENSOR);
      }
    }
  }
  // 3D printer indicator ->
  if (GALOPED_DISPLAY_3DP_TP == galoped_info.display_mode) {
    // This is Single-printer, Bi-Axial display (Temperature+Progress)
    uint8_t slot = 0;
    if (PrinterisDataChanged(slot)) {
      // Status changed, reload logic
      uint8_t progress = PrinterGetProgress(slot);
      int32_t temperature = PrinterGetNozzleTemp(slot);
      const char* status = PrinterGetStatusStr(slot);
      AddLog(LOG_LEVEL_DEBUG, PSTR("PRT: Printer status change: status %s, temperature: %d, progress: %d"),
        status, temperature, (int)progress
      );
      // Execute command gauge 1
      GalopedCommandValue(1, temperature);
      // Execute command gauge 2
      GalopedCommandValue(2, progress);

      // Update color?
      if (PrinterisStateChanged(slot)) {
        if (light_on && GALOPED_RGB_DYNAMIC == galoped_settings.rgb_mode) {
          const char * color_hs = PrinterGetStatusColorHS(slot);
          if (color_hs) {
            snprintf_P(galoped_buf, galoped_buf_size, PSTR("HSBColor %s"), color_hs);
            ExecuteCommand(galoped_buf, SRC_SENSOR);
          }
        }
      }
    }
  }
  if (GALOPED_DISPLAY_3DP_P == galoped_info.display_mode || GALOPED_DISPLAY_3DP_PP == galoped_info.display_mode) {
    // This is Printer Progress only (Progress or Progress+Progress)
    uint8_t slot_max = (GALOPED_DISPLAY_3DP_P == galoped_info.display_mode) ? 1 : 2;
    for (uint8_t slot=0; slot<slot_max; slot++) {
      if (PrinterisDataChanged(slot)) {
        // Status changed, reload logic
        uint8_t progress = PrinterGetProgress(slot);
        const char* status = PrinterGetStatusStr(slot);
        AddLog(LOG_LEVEL_DEBUG, PSTR("PRT: Printer %d status change: status %s, progress: %d"),
          (int)slot, status, (int)progress
        );
        // Execute command gauge 1
        GalopedCommandValue(slot + 1, progress);
        // Update color?
        if (PrinterisStateChanged(slot)) {
          if (light_on && GALOPED_RGB_DYNAMIC == galoped_settings.rgb_mode) {
            const char * color_hs = PrinterGetStatusColorHS(slot);
            if (color_hs) {
              snprintf_P(galoped_buf, galoped_buf_size, PSTR("HSBColor %s"), color_hs);
              ExecuteCommand(galoped_buf, SRC_SENSOR);
            }
          }
        }
      }
    }
  }
}

// External commands
void GalopedHandlerCommand(void) {
  // ?
}

void GalopedHandlerCommandZero(void) {}

void GalopedHandlerCommandSet(void) {
  uint32_t index = XdrvMailbox.index;
  int32_t position = XdrvMailbox.payload;

  // In not (yet) init -> exit
  if (!galoped_info.loaded) {
    return;
  }

  GalopedCommandValue(index, position);
}

bool GalopedCommandValue(uint32_t index, int32_t position) {
  // In not (yet) init -> exit
  if (!galoped_info.loaded) {
    Response_P(PSTR("{\"Galoped\":{\"error\":\"Config file not loaded\"}}"));
    return false;
  }

  // Device can have up to GALOPED_GAUGES_NUM drives: test index validity (we dont support all-set command)
  // Check that index matches configured one and drive has valid config
  if (index < 1 || index > GALOPED_GAUGES_NUM || !galoped_gauges[index-1].set) {
    Response_P(PSTR("{\"Galoped\":{\"error\":\"Invalid drive index %u\"}}"), index);
    return false;
  }

  // We have valid index, make a pointer to proper one
  GalopedGauge * gauge = &galoped_gauges[index-1];

  // Sanity check
  if (position < gauge->min) { position = gauge->min; }
  if (position > gauge->max) { position = gauge->max; }

  // Save value set
  gauge->value = position;

  // Calculate steps -> units with corrected value, started from min, respecting dead zone
  float stepsCommand = gauge->steps_dead_zone + (gauge->steps_per_unit * (float)(position - gauge->min));

  // Save values to FRAM
  GalopedFramWriteUint16((index-1)*2, (uint16_t)stepsCommand);

  // Issue drive command
  snprintf_P(galoped_buf, galoped_buf_size, PSTR("GaugeSet%u %d"), index, (int)stepsCommand);
  ExecuteCommand(galoped_buf, SRC_SENSOR);

  // Write response
  Response_P(PSTR("{\"Galoped\":{\"%s\":{\"cmd\":\"set\",\"value\":%d,\"unit\":\"%s\",\"steps\":%d}}}"),
    gauge->name, position, gauge->unit, (int)stepsCommand
  );

  return true;
}

#endif  // USE_GALOPED
