// web_ui.h - HTTP interface. Included once by color_organ.ino (after the
// globals and core functions it uses), so it is part of the same build unit.
//
// Rules this file follows (and new handlers must follow):
//   1. Pages are STREAMED through PageWriter's fixed buffer. Never build a page
//      in a String: an 8 KB String grown by += reallocates dozens of times and
//      is how long-running ESP32s fragment their heap.
//   2. A URL that changes something is never left in the address bar. After the
//      change we answer 303 -> the clean page URL. Phones reload background
//      tabs on their own; with "/cycler?switch=1" in the bar every such reload
//      silently switched the mode again.
//   3. Every numeric argument is parsed strictly and range-checked before use.
//   4. Handlers never block (no delay()); they set state the main loop acts on.
#pragma once

// ---------------------------------------------------------------- page writer
class PageWriter : public Print {
public:
  void begin(const char *contentType = "text/html") {
    _len = 0;
    server.sendHeader("Cache-Control", "no-store");
    server.setContentLength(CONTENT_LENGTH_UNKNOWN);   // chunked transfer
    server.send(200, contentType, "");
  }
  size_t write(uint8_t c) override {
    if (_len >= sizeof(_buf)) flushBuf();
    _buf[_len++] = (char)c;
    return 1;
  }
  size_t write(const uint8_t *data, size_t n) override {
    size_t done = 0;
    while (done < n) {
      if (_len >= sizeof(_buf)) flushBuf();
      size_t room = sizeof(_buf) - _len;
      size_t take = (n - done < room) ? (n - done) : room;
      memcpy(_buf + _len, data + done, take);
      _len += take;
      done += take;
    }
    return n;
  }
  using Print::write;
  void end() {
    flushBuf();
    server.sendContent("", 0);   // zero-length chunk terminates the response
  }
private:
  void flushBuf() {
    // A stalled client can hold each write for up to 5 s (HTTP_MAX_SEND_WAIT).
    // A page is a bounded number of chunks, so feeding the watchdog here caps
    // the worst case at a short LED freeze instead of a reboot.
    feedLoopWDT();
    if (_len) server.sendContent(_buf, _len);
    _len = 0;
  }
  char _buf[1024];
  size_t _len = 0;
};

PageWriter page;

// ---------------------------------------------------------------- static text
const char COMMON_CSS[] =
  "body { font-family: Arial, sans-serif; text-align: center; background: #1a1a1a; color: #fff; padding: 20px; }"
  "h1 { color: #4CAF50; }"
  "button { background: #4CAF50; color: white; border: none; padding: 20px 40px; margin: 10px; font-size: 18px; cursor: pointer; border-radius: 5px; }"
  "button:hover { background: #45a049; }"
  "button:active { background: #3d8b40; }"
  "button.small { padding: 8px 16px; font-size: 14px; }"
  "button.cur { outline: 3px solid #fff; }"
  ".back-btn { background: #666; }"
  ".back-btn:hover { background: #555; }"
  ".off-btn { background: #f44336; }"
  ".off-btn:hover { background: #da190b; }"
  ".cycler-btn { background: #2196F3; }"
  ".cycler-btn:hover { background: #0b7dda; }"
  ".pixelchase-btn { background: #9C27B0; }"
  ".pixelchase-btn:hover { background: #7B1FA2; }"
  ".singlecolor-btn { background: #9C27B0; }"
  ".singlecolor-btn:hover { background: #7B1FA2; }"
  ".status { margin: 20px; padding: 10px; background: #333; border-radius: 5px; }"
  ".warn { margin: 20px; padding: 10px; background: #b71c1c; border-radius: 5px; }"
  ".hint { color: #aaa; font-size: 13px; margin: 4px 10px 14px 10px; }"
  ".diag { margin-top: 30px; font-size: 12px; color: #888; }"
  ".diag a { color: #aaa; }"
  "#st { position: fixed; top: 8px; right: 8px; padding: 4px 10px; border-radius: 4px; font-size: 13px; background: #333; color: #8f8; min-height: 16px; }"
  "#st.err { background: #b71c1c; color: #fff; }"
  "input[type='range'] { width: 300px; max-width: 90%; margin: 10px; }"
  "input[type='number'] { font-size: 16px; padding: 6px; width: 90px; }"
  "select { font-size: 16px; padding: 6px; }"
  "input[type='color'] { width: 100px; height: 50px; margin: 10px; border: none; border-radius: 5px; cursor: pointer; }"
  "label { display: block; margin: 10px; }"
  "label.opt { display: inline-block; margin: 4px 12px; }";

// Shared page script. Settings are saved in the background (no page change):
//   set('name=value')  -> GET <this page>?ajax=1&name=value, result shown in #st
const char COMMON_JS[] =
  "<div id='st'></div><script>"
  "function show(id,v){document.getElementById(id).textContent=v;}"
  "function set(q,done){var s=document.getElementById('st');s.className='';s.textContent='saving...';"
  "fetch(location.pathname+'?ajax=1&'+q).then(function(r){if(r.ok){s.textContent='saved';if(done)done();}"
  "else{s.className='err';s.textContent='not saved (error '+r.status+')';}})"
  ".catch(function(){s.className='err';s.textContent='device not reachable';});}"
  "function rgbq(h){return 'r='+parseInt(h.substr(1,2),16)+'&g='+parseInt(h.substr(3,2),16)+'&b='+parseInt(h.substr(5,2),16);}"
  "</script>";

const char BACK_BUTTON[] =
  "<p><button class='back-btn' onclick=\"window.location.href='/'\">Back to Main</button></p></body></html>";

const char *const BAND_NAMES[dsp::NUM_BANDS] = { "Low (Bass)", "Med-Low", "Med-High", "High (Treble)" };

void pageHead(const char *title, const char *heading) {
  page.begin();
  page.print("<!DOCTYPE html><html><head><meta name='viewport' content='width=device-width, initial-scale=1'><title>");
  page.print(title);
  page.print("</title><style>");
  page.print(COMMON_CSS);
  page.print("</style></head><body>");
  page.print(COMMON_JS);
  page.print("<h1>");
  page.print(heading);
  page.print("</h1>");
}

void pageHex(const uint8_t rgb[3]) {
  page.printf("#%02X%02X%02X", rgb[0], rgb[1], rgb[2]);
}

// "Status: Active ..." or the inactive notice plus a switch button.
void pageModeStatus(Mode m, const char *activeText, const char *path, const char *cssClass,
                    const char *label) {
  if (effectiveMode() == m && !g_mappingMode) {
    page.print("<div class='status'>Status: Active - ");
    page.print(activeText);
    page.print("</div>");
  } else {
    page.print("<div class='status'>Status: Inactive</div><p><button");
    if (cssClass) { page.print(" class='"); page.print(cssClass); page.print("'"); }
    page.print(" onclick=\"window.location.href='");
    page.print(path);
    page.print("?switch=1'\">Switch to ");
    page.print(label);
    page.print(" Mode</button></p>");
  }
}

// <label>Text: <span id=ID>VALUE</span></label><input type=range ...> that
// updates the span while dragging and saves `arg` on release.
void pageSlider(const char *text, const char *id, const char *arg, int lo, int hi, int value,
                const char *onInputExtra) {
  page.printf("<label>%s: <span id='%s'>%d</span></label>", text, id, value);
  page.printf("<input type='range' id='%sS' min='%d' max='%d' value='%d' ", id, lo, hi, value);
  page.printf("oninput=\"show('%s',this.value);%s\" ", id, onInputExtra ? onInputExtra : "");
  page.printf("onchange=\"set('%s='+this.value)\">", arg);
}

void pageRadio(const char *group, const char *value, bool checked, const char *label) {
  page.printf("<label class='opt'><input type='radio' name='%s' value='%s' %s", group, value, checked ? "checked" : "");
  page.printf(" onchange=\"set('%s=%s')\"> %s</label>", group, value, label);
}

void pageOption(const char *value, bool selected, const char *label) {
  page.printf("<option value='%s'%s>%s</option>", value, selected ? " selected" : "", label);
}

void pageHint(const char *text) {
  page.print("<div class='hint'>");
  page.print(text);
  page.print("</div>");
}

// ---------------------------------------------------------------- arg parsing
// Strict decimal parse with range check. Returns false (out untouched) on a
// missing arg, empty string, trailing junk or out-of-range value.
bool argLong(const char *name, long lo, long hi, long &out) {
  if (!server.hasArg(name)) return false;
  String v = server.arg(name);
  const char *s = v.c_str();
  if (*s == '\0') return false;
  char *end = nullptr;
  long x = strtol(s, &end, 10);
  if (end == s || *end != '\0') return false;
  if (x < lo || x > hi) return false;
  out = x;
  return true;
}

// Same, but clamps instead of rejecting (used for the legacy pixel fields).
bool argLongClamped(const char *name, long lo, long hi, long &out) {
  long x;
  if (!argLong(name, -2147483647L, 2147483647L, x)) return false;
  out = (x < lo) ? lo : (x > hi) ? hi : x;
  return true;
}

// "RRGGBB" or "#RRGGBB", exactly six hex digits.
bool argHexColor(const char *name, uint8_t rgb[3]) {
  if (!server.hasArg(name)) return false;
  String v = server.arg(name);
  const char *s = v.c_str();
  if (*s == '#') s++;
  if (strlen(s) != 6) return false;
  for (int i = 0; i < 6; ++i) {
    if (!isxdigit((unsigned char)s[i])) return false;
  }
  unsigned long c = strtoul(s, nullptr, 16);
  rgb[0] = (uint8_t)((c >> 16) & 0xFF);
  rgb[1] = (uint8_t)((c >> 8) & 0xFF);
  rgb[2] = (uint8_t)(c & 0xFF);
  return true;
}

bool argRGB(uint8_t rgb[3]) {
  long r, g, b;
  if (!argLong("r", 0, 255, r) || !argLong("g", 0, 255, g) || !argLong("b", 0, 255, b)) return false;
  rgb[0] = (uint8_t)r; rgb[1] = (uint8_t)g; rgb[2] = (uint8_t)b;
  return true;
}

bool argSwitchRequested() {
  return server.hasArg("switch") && server.arg("switch") == "1";
}

void sendPlain(int code, const char *text) {
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "text/plain", text);
}

void sendRedirect(const char *path) {
  server.sendHeader("Location", path);
  server.sendHeader("Cache-Control", "no-store");
  server.send(303, "text/plain", "");
}

// Common tail of every page handler:
//   ajax=1      -> background fetch(): tiny "OK"
//   any args    -> something was changed by a navigation: redirect to clean URL
//   no args     -> render the page
void finishRequest(const char *path, void (*sendPage)()) {
  if (server.hasArg("ajax")) {
    sendPlain(200, "OK");
  } else if (server.args() > 0) {
    sendRedirect(path);
  } else {
    sendPage();
  }
}

// ---------------------------------------------------------------- pages
void pageModeButton(Mode m, const char *cssClass, const char *href, const char *label) {
  bool cur = (effectiveMode() == m) && !g_mappingMode;
  page.printf("<button class='%s%s' onclick=\"window.location.href='%s'\">%s%s</button><br>",
              cssClass, cur ? " cur" : "", href, label, cur ? " (running)" : "");
}

void sendRootPage() {
  pageHead("vTree-mini Control", "vTree-mini Control");
  if (g_safeMode) {
    page.print("<div class='warn'>SAFE MODE: the firmware crashed repeatedly right after boot, "
               "so it started with the LEDs off. Pick a mode to resume, and check "
               "<a href='/status' style='color:#fff'>/status</a> for the reset reason.</div>");
  }
  if (g_mappingMode) {
    page.print("<div class='status'>LED mapping in progress - modes are paused</div>");
  }

  page.print("<p>Select a mode:</p>");
  pageModeButton(MODE_OFF, "off-btn", "/off?switch=1", "OFF");
  pageModeButton(MODE_COLOR_ORGAN, "", "/colororgan", "COLOR ORGAN");
  pageModeButton(MODE_CYCLER, "cycler-btn", "/cycler", "CYCLER");
  pageModeButton(MODE_PIXEL_CHASE, "pixelchase-btn", "/pixelchase", "PIXEL CHASE");
  pageModeButton(MODE_SINGLE_COLOR, "singlecolor-btn", "/singlecolor", "SINGLE COLOR");
  pageModeButton(MODE_RANDOM_COLOR_ORGAN, "", "/randomcolororgan", "RANDOM COLOR ORGAN");
  pageModeButton(MODE_ROOFLINE, "cycler-btn", "/roofline", "ROOFLINE");
  pageModeButton(MODE_ROOFLINE_SHOW, "cycler-btn", "/roofline", "ROOFLINE SHOW");
  pageHint("OFF switches immediately. The others open their settings page; press &quot;Switch&quot; there to start the mode.");

  page.print("<hr><h2>Strip</h2>");
  page.printf("<label>Number of pixels on the strip (1-%d):</label>", MAX_PIXELS);
  page.printf("<input type='number' id='px' min='1' max='%d' value='%u' inputmode='numeric' onchange='savePixels(this)'>",
              MAX_PIXELS, (unsigned)cfg.totalPixels);
  pageHint("Set this to the real number of LEDs. Every mode spreads itself over this many pixels, so if it is "
           "too high the patterns run off the end of the strip (and the audio modes slow down). "
           "The strip flashes red for a second when it changes.");
  page.print("<label>Colour order of the LEDs:</label>");
  pageRadio("colorOrder", "grb", cfg.colorOrder == COLOR_ORDER_GRB, "GRB (most WS2812 strips)");
  pageRadio("colorOrder", "rgb", cfg.colorOrder == COLOR_ORDER_RGB, "RGB (most WS2811 pixel strings)");
  pageHint("If red and green are swapped on the strip, pick the other one.");

  page.print("<hr><h2>Global Brightness</h2>");
  pageSlider("Brightness", "gb", "globalBrightness", 0, 255, cfg.brightness, nullptr);
  pageHint("Scales every mode. 255 = full power.");

  page.printf("<script>function savePixels(el){var n=parseInt(el.value,10);if(isNaN(n))n=%u;"
              "if(n<1)n=1;if(n>%d)n=%d;el.value=n;set('pixels='+n);}</script>",
              (unsigned)cfg.totalPixels, MAX_PIXELS, MAX_PIXELS);

  page.printf("<div class='diag'>%s &middot; firmware %s &middot; up ", g_hostname, FW_VERSION);
  uint32_t upSec = (uint32_t)(esp_timer_get_time() / 1000000LL);
  page.printf("%lud %02luh %02lum", (unsigned long)(upSec / 86400UL),
              (unsigned long)((upSec / 3600UL) % 24UL), (unsigned long)((upSec / 60UL) % 60UL));
  page.printf(" &middot; last reset: %s &middot; <a href='/status'>status</a> &middot; <a href='/update'>update</a></div>",
              resetReasonName(g_resetReason));
  page.print("</body></html>");
  page.end();
}

void pageBandColorPickers() {
  for (int b = 0; b < dsp::NUM_BANDS; ++b) {
    page.printf("<label>%s:</label><input type='color' value='", BAND_NAMES[b]);
    pageHex(cfg.bandColor[b]);
    page.printf("' onchange=\"set('band=%d&'+rgbq(this.value))\">", b);
  }
}

void sendColorOrganPage() {
  pageHead("Color Organ Mode - vTree-mini", "Color Organ Mode");
  pageModeStatus(MODE_COLOR_ORGAN, "Audio-reactive visualization running", "/colororgan", nullptr, "COLOR ORGAN");

  page.print("<h2>Band Colors</h2>");
  pageBandColorPickers();
  page.print("<p><button class='small' onclick=\"window.location.href='/colororgan?reset=1'\">Reset to Default Colors</button></p>");

  page.print("<hr><h2>Layout</h2>");
  pageSlider("Pixels per Channel", "ppc", "pixelsPerChannel", 1, ORGAN_MAX_PPC, cfg.organPixelsPerChannel, "upd()");
  pageSlider("Number of Repeats", "rep", "repeats", 1, ORGAN_MAX_REPEATS, cfg.organRepeats, "upd()");
  page.print("<div class='status' id='sum'></div>"
             "<p><button class='small' onclick='fit()'>Fit pixels per channel to the strip</button></p>");
  pageHint("The four bands are laid out from the first pixel, each &quot;Pixels per Channel&quot; wide, and the "
           "whole group is repeated &quot;Repeats&quot; times.");

  page.print("<label>Color Mode:</label>");
  pageRadio("colorMode", "continuous", cfg.organColorMode == COLOR_CONTINUOUS, "Continuous (a,b,c,d,a,b,c,d)");
  pageRadio("colorMode", "mirrored", cfg.organColorMode == COLOR_MIRRORED, "Mirrored (a,b,c,d,d,c,b,a)");
  pageHint("Mirrored reverses every second repeat, so it needs at least 2 repeats to look any different.");

  page.print("<hr><h2>Response</h2><label>Visual Mode:</label>");
  pageRadio("visualMode", "dimming", cfg.organVisualMode == VISUAL_DIMMING, "Dimming (whole band gets brighter)");
  pageRadio("visualMode", "vu", cfg.organVisualMode == VISUAL_VU, "VU Meter (more pixels light up)");
  page.print("<label>VU Meter fill direction:</label>");
  pageRadio("motionMode", "forward", cfg.organMotionMode == MOTION_FORWARD, "From one end");
  pageRadio("motionMode", "mirrored", cfg.organMotionMode == MOTION_MIRRORED, "From both ends");
  pageHint("Fill direction only applies to VU Meter; Dimming ignores it.");

  page.print("<hr><h2>Bands</h2><label>Band tuning:</label>");
  pageRadio("bandMode", "adaptive", cfg.organBandMode == BANDS_ADAPTIVE, "Self-tuning (follows the music)");
  pageRadio("bandMode", "fixed", cfg.organBandMode == BANDS_FIXED, "Fixed (80 / 300 / 1000 / 3500 Hz)");
  page.print("<div class='status' id='edges'>&nbsp;</div>");
  pageHint("Self-tuning splits the last 30 seconds of music into four equal shares of energy, "
           "so every band stays busy, and follows the music as it changes. Fixed is the original "
           "frequency layout.");

  page.printf("<script>var T=%u;", (unsigned)cfg.totalPixels);
  page.print("function upd(){var p=+document.getElementById('ppcS').value,r=+document.getElementById('repS').value,u=4*p*r;"
             "var t='Pattern: 4 bands &times; '+p+' px &times; '+r+' repeat'+(r>1?'s':'')+' = '+u+' pixels. Strip: '+T+'. ';"
             "if(u>T)t+='The last '+(u-T)+' pixels of the pattern do not fit and are cut off.';"
             "else if(u<T)t+='The last '+(T-u)+' pixels of the strip stay dark.';"
             "else t+='Fills the strip exactly.';"
             "document.getElementById('sum').innerHTML=t;}"
             "function fit(){var r=+document.getElementById('repS').value,p=Math.floor(T/(4*r));");
  page.printf("if(p<1)p=1;if(p>%d)p=%d;", ORGAN_MAX_PPC, ORGAN_MAX_PPC);
  page.print("document.getElementById('ppcS').value=p;show('ppc',p);upd();set('pixelsPerChannel='+p);}"
             "upd();"
             "function pe(){fetch('/status?peek=1').then(function(r){return r.json();}).then(function(j){"
             "var h=j.edges_hz,t='Bands now: '+h.join(' &ndash; ')+' Hz';"
             "if(j.band_mode=='adaptive'&&j.tune_signal_s<5)t+=' (listening&hellip;)';"
             "var g='';for(var i=0;i<j.bands.length;i++)g+=(j.bands[i].gated?' muted':' '+Math.round(j.bands[i].out*100)+'%');"
             "document.getElementById('edges').innerHTML=t+'<br>Levels:'+g+\"<br><a href='/spectrum' style='color:#aaa'>spectrum</a>\";}).catch(function(){});}"
             "pe();setInterval(pe,2000);</script>");
  page.print(BACK_BUTTON);
  page.end();
}

void sendCyclerPage() {
  pageHead("Cycler Mode - vTree-mini", "Cycler Mode");
  pageModeStatus(MODE_CYCLER, "Color chasing effect running", "/cycler", "cycler-btn", "CYCLER");

  page.print("<h3>Style</h3><select onchange=\"set('style='+this.value)\">");
  pageOption("0", cfg.cyclerStyle == 0, "Dreamy Pastel");
  pageOption("1", cfg.cyclerStyle == 1, "Vibrant Rainbow");
  pageOption("2", cfg.cyclerStyle == 2, "Vibrant Rainbow, 2x speed");
  pageOption("3", cfg.cyclerStyle == 3, "Vibrant Rainbow, 4x speed");
  pageOption("4", cfg.cyclerStyle == 4, "Custom Gradient");
  page.print("</select>");

  pageSlider("Frame time (ms)", "spd", "speed", 25, 150, cfg.cyclerSpeed, nullptr);
  pageHint("Time between animation steps. Lower = faster and smoother.");

  page.printf("<label>Color cycles across the strip: <span id='den'>%u.%u</span></label>",
              (unsigned)(cfg.cyclerDensity / 10), (unsigned)(cfg.cyclerDensity % 10));
  page.printf("<input type='range' min='10' max='200' value='%u' ", (unsigned)cfg.cyclerDensity);
  page.print("oninput=\"show('den',(this.value/10).toFixed(1))\" onchange=\"set('density='+this.value)\">");
  pageHint("1 = the whole strip shows one pass through the colors; 20 = twenty short passes.");

  page.print("<label>Direction:</label>");
  pageRadio("dir", "1", cfg.cyclerDirection == 1, "Forward");
  pageRadio("dir", "-1", cfg.cyclerDirection == -1, "Reverse");

  page.print("<hr><h3>Custom Gradient</h3>");
  pageHint("Only used by the &quot;Custom Gradient&quot; style.");
  pageSlider("Number of colors used", "nc", "gradient_colors", 2, CYCLER_MAX_GRADIENT_COLORS, cfg.gradientNumColors, "dim()");
  page.print("<label>Blend:</label><select onchange=\"set('gradient_blend='+this.value)\">");
  pageOption("hsv", cfg.gradientBlendMode == GRADIENT_BLEND_HSV, "Through the color wheel (HSV)");
  pageOption("rgb", cfg.gradientBlendMode == GRADIENT_BLEND_RGB, "Straight crossfade (RGB)");
  page.print("</select><br>");
  for (int i = 0; i < CYCLER_MAX_GRADIENT_COLORS; ++i) {
    page.printf("<label class='opt' id='gl%d'>Color %d <input type='color' value='", i, i + 1);
    pageHex(cfg.gradientColors[i]);
    page.printf("' onchange=\"set('gradient_color_%d='+this.value.substring(1))\"></label>", i);
  }
  page.print("<script>function dim(){var n=+document.getElementById('ncS').value;"
             "for(var i=0;i<5;i++)document.getElementById('gl'+i).style.opacity=(i<n)?1:0.3;}dim();</script>");
  page.print(BACK_BUTTON);
  page.end();
}

void sendPixelChasePage() {
  pageHead("Pixel Chase Mode - vTree-mini", "Pixel Chase Mode");
  pageModeStatus(MODE_PIXEL_CHASE, "One lit pixel running along the strip", "/pixelchase", "pixelchase-btn", "PIXEL CHASE");
  page.print("<label>Color:</label><input type='color' value='");
  pageHex(cfg.chaseColor);
  page.print("' onchange=\"set('color='+this.value.substring(1))\">");
  pageSlider("Step time (ms)", "spd", "speed", 25, 150, cfg.chaseSpeed, nullptr);
  pageHint("One pixel at a time runs the whole length of the strip. Lower = faster.");
  page.print(BACK_BUTTON);
  page.end();
}

void sendSingleColorPage() {
  pageHead("Single Color Mode - vTree-mini", "Single Color Mode");
  pageModeStatus(MODE_SINGLE_COLOR, "Solid color display", "/singlecolor", "singlecolor-btn", "SINGLE COLOR");
  page.print("<label>Color:</label><input type='color' value='");
  pageHex(cfg.singleColor);
  page.print("' onchange=\"set(rgbq(this.value))\">");
  pageHint("The whole strip, scaled by the global brightness on the main page.");
  page.print(BACK_BUTTON);
  page.end();
}

// ---------------------------------------------------------------- roofline
static const char *const ROOF_SOURCES[roofline::SRC_COUNT] = {
  "Single colour", "Blocks (bulbs per colour)", "Scattered", "Gradient", "Mirrored gradient", "Rainbow" };
static const char *const ROOF_CMOTIONS[roofline::CM_COUNT] = {
  "Fixed", "Step to next colour", "Slide along the string", "Hue drift", "Breathe between colours", "Reshuffle (scattered)" };
static const char *const ROOF_BMOTIONS[roofline::BM_COUNT] = {
  "Steady", "Waves", "Comet", "Paint (fill, then clear)", "Stacker", "Breathe (slo-glo)", "Pulse", "Sequential blocks", "Firework" };
static const char *const ROOF_DIRS[roofline::DIR_COUNT] = { "Forward", "Backward", "Middle out", "Out to middle" };
static const char *const ROOF_OVERLAYS[roofline::OV_COUNT] = {
  "None", "Twinkle", "Sparkle", "Glisten", "Candle flicker", "Snowfall", "Lightning" };

void pageSelect(const char *label, const char *arg, const char *const *names, int count, int value) {
  page.printf("<label>%s:</label><select onchange=\"set('%s='+this.value)\">", label, arg);
  for (int i = 0; i < count; ++i) {
    char v[12];
    snprintf(v, sizeof(v), "%d", i);
    pageOption(v, value == i, names[i]);
  }
  page.print("</select>");
}

void sendRooflinePage() {
  pageHead("Roofline - vTree-mini", "Roofline");
  pageModeStatus(MODE_ROOFLINE, "Roofline pattern running", "/roofline", "cycler-btn", "ROOFLINE");
  pageModeStatus(MODE_ROOFLINE_SHOW, "Roofline show running (scenes rotate)", "/roofline?show=1", "cycler-btn", "ROOFLINE SHOW");
  pageHint("Pattern shows one pick from each list below. Show rotates through the scenes ticked at the bottom, "
           "using the same colours, bulbs per colour, gap and spacing.");

  page.print("<hr><h2>Colours</h2>");
  pageSlider("Colours used", "nc", "ncolors", 1, roofline::MAX_COLORS, cfg.roofNumColors, "dim()");
  page.print("<br>");
  for (int i = 0; i < roofline::MAX_COLORS; ++i) {
    page.printf("<label class='opt' id='gl%d'>%d <input type='color' value='", i, i + 1);
    pageHex(cfg.roofColor[i]);
    page.printf("' onchange=\"set('color_%d='+this.value.substring(1))\"></label>", i);
  }
  pageSelect("Colour layout", "source", ROOF_SOURCES, roofline::SRC_COUNT, cfg.roofSource);
  pageSelect("Colour motion", "cmotion", ROOF_CMOTIONS, roofline::CM_COUNT, cfg.roofColorMotion);
  pageSlider("Bulbs per colour", "dots", "dots", 1, 90, cfg.roofDots, nullptr);
  pageSlider("Dark bulbs between colours", "gap", "gap", 0, 20, cfg.roofGap, nullptr);
  pageSlider("Bulb spacing (light every n-th pixel)", "sp", "spacing", 1, 12, cfg.roofSpacing, nullptr);

  page.print("<hr><h2>Motion</h2>");
  pageSelect("Brightness motion", "bmotion", ROOF_BMOTIONS, roofline::BM_COUNT, cfg.roofBrightMotion);
  pageSelect("Direction", "dir", ROOF_DIRS, roofline::DIR_COUNT, cfg.roofDirection);
  pageSlider("Speed", "spd", "speed", 1, 100, cfg.roofSpeed, nullptr);

  page.print("<hr><h2>Overlay</h2>");
  pageSelect("Sparkle", "overlay", ROOF_OVERLAYS, roofline::OV_COUNT, cfg.roofOverlay);
  pageSlider("Amount", "am", "amount", 0, 100, cfg.roofAmount, nullptr);

  page.print("<hr><h2>Show</h2>");
  pageSlider("Seconds per scene", "dw", "dwell", 5, 240, cfg.roofShowDwellS, nullptr);
  page.print("<div>");
  for (int i = 0; i < roofline::SCENE_COUNT; ++i) {
    page.printf("<label class='opt'><input type='checkbox' %s onchange=\"set('scene=%d&on='+(this.checked?1:0))\"> %s</label>",
                (cfg.roofShowMask & (1u << i)) ? "checked" : "", i, roofline::SCENES[i].name);
  }
  page.print("</div>");
  page.print("<script>function dim(){var n=+document.getElementById('ncS').value;"
             "for(var i=0;i<5;i++)document.getElementById('gl'+i).style.opacity=(i<n)?1:0.3;}dim();</script>");
  page.print(BACK_BUTTON);
  page.end();
}

void sendRandomColorOrganPage() {
  pageHead("Random Color Organ Mode - vTree-mini", "Random Color Organ Mode");
  pageModeStatus(MODE_RANDOM_COLOR_ORGAN, "Audio-reactive visualization with random pixel distribution",
                 "/randomcolororgan", nullptr, "RANDOM COLOR ORGAN");
  page.print("<h2>Band Colors</h2>");
  pageBandColorPickers();
  pageHint("Shared with Color Organ mode.");
  page.printf("<p><small>Every one of the %u pixels is assigned to one of the 4 bands at random, "
              "and the assignment is reshuffled every 10 seconds.</small></p>", (unsigned)cfg.totalPixels);
  page.print(BACK_BUTTON);
  page.end();
}

// ---------------------------------------------------------------- handlers
void handleRoot() {
  bool stripChanged = false;

  if (server.hasArg("colorOrder")) {
    String order = server.arg("colorOrder");
    uint8_t wanted = cfg.colorOrder;
    if (order == "grb") wanted = COLOR_ORDER_GRB;
    else if (order == "rgb") wanted = COLOR_ORDER_RGB;
    if (wanted != cfg.colorOrder) {
      cfg.colorOrder = wanted;
      stripChanged = true;
    }
  }

  long v;
  if (argLong("globalBrightness", 0, 255, v)) {
    cfg.brightness = (uint8_t)v;
    g_forceDraw = true;
    settingsMarkDirty();
  }

  if (argLong("pixels", 1, MAX_PIXELS, v) && (uint16_t)v != cfg.totalPixels) {
    cfg.totalPixels = (uint16_t)v;
    stripChanged = true;
  }

  if (stripChanged) applyStripChange();
  finishRequest("/", sendRootPage);
}

// /off            -> API: blank the strip right now, mode untouched (LED mapper)
// /off?switch=1   -> UI: switch to OFF mode
void handleOff() {
  if (server.hasArg("switch")) {
    requestMode(MODE_OFF);
    sendRedirect("/");
    return;
  }
  stripBlank();
  sendPlain(200, "OK");
}

bool handleBandColorArgs() {
  long band;
  uint8_t rgb[3];
  if (argLong("band", 0, dsp::NUM_BANDS - 1, band) && argRGB(rgb)) {
    memcpy(cfg.bandColor[band], rgb, 3);
    settingsMarkDirty();
    return true;
  }
  return false;
}

void handleColorOrgan() {
  if (argSwitchRequested()) requestMode(MODE_COLOR_ORGAN);

  if (server.hasArg("reset") && server.arg("reset") == "1") {
    memcpy(cfg.bandColor, BAND_COLOR_DEFAULT, sizeof(cfg.bandColor));
    settingsMarkDirty();
  }
  handleBandColorArgs();

  long v;
  if (argLong("pixelsPerChannel", 1, ORGAN_MAX_PPC, v)) { cfg.organPixelsPerChannel = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("repeats", 1, ORGAN_MAX_REPEATS, v)) { cfg.organRepeats = (uint8_t)v; settingsMarkDirty(); }
  if (server.hasArg("colorMode")) {
    String m = server.arg("colorMode");
    if (m == "mirrored") { cfg.organColorMode = COLOR_MIRRORED; settingsMarkDirty(); }
    else if (m == "continuous") { cfg.organColorMode = COLOR_CONTINUOUS; settingsMarkDirty(); }
  }
  if (server.hasArg("visualMode")) {
    String m = server.arg("visualMode");
    if (m == "dimming") { cfg.organVisualMode = VISUAL_DIMMING; settingsMarkDirty(); }
    else if (m == "vu") { cfg.organVisualMode = VISUAL_VU; settingsMarkDirty(); }
  }
  if (server.hasArg("motionMode")) {
    String m = server.arg("motionMode");
    if (m == "forward") { cfg.organMotionMode = MOTION_FORWARD; settingsMarkDirty(); }
    else if (m == "mirrored") { cfg.organMotionMode = MOTION_MIRRORED; settingsMarkDirty(); }
  }
  if (server.hasArg("bandMode")) {
    String m = server.arg("bandMode");
    if (m == "adaptive") { cfg.organBandMode = BANDS_ADAPTIVE; settingsMarkDirty(); }
    else if (m == "fixed") { cfg.organBandMode = BANDS_FIXED; settingsMarkDirty(); }
  }
  finishRequest("/colororgan", sendColorOrganPage);
}

void handleCycler() {
  if (argSwitchRequested()) requestMode(MODE_CYCLER);

  long v;
  if (argLong("style", 0, 4, v)) { cfg.cyclerStyle = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("speed", 25, 150, v)) { cfg.cyclerSpeed = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("density", 10, 200, v)) { cfg.cyclerDensity = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("dir", -1, 1, v) && v != 0) { cfg.cyclerDirection = (int8_t)v; settingsMarkDirty(); }
  if (argLongClamped("pixels", 1, MAX_PIXELS, v)) { cfg.cyclerPixels = (uint16_t)v; settingsMarkDirty(); }
  if (argLong("gradient_colors", 2, CYCLER_MAX_GRADIENT_COLORS, v)) { cfg.gradientNumColors = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("gradient_pixels", 0, 20, v)) { cfg.gradientPixelsPerSegment = (uint8_t)v; settingsMarkDirty(); }
  if (server.hasArg("gradient_blend")) {
    String blend = server.arg("gradient_blend");
    if (blend == "rgb") { cfg.gradientBlendMode = GRADIENT_BLEND_RGB; settingsMarkDirty(); }
    else if (blend == "hsv") { cfg.gradientBlendMode = GRADIENT_BLEND_HSV; settingsMarkDirty(); }
  }
  for (int i = 0; i < CYCLER_MAX_GRADIENT_COLORS; ++i) {
    char name[20];
    snprintf(name, sizeof(name), "gradient_color_%d", i);
    uint8_t rgb[3];
    if (argHexColor(name, rgb)) {
      memcpy(cfg.gradientColors[i], rgb, 3);
      settingsMarkDirty();
    }
  }
  finishRequest("/cycler", sendCyclerPage);
}

void handlePixelChase() {
  if (argSwitchRequested()) requestMode(MODE_PIXEL_CHASE);

  long v;
  uint8_t rgb[3];
  if (argLong("speed", 25, 150, v)) { cfg.chaseSpeed = (uint8_t)v; settingsMarkDirty(); }
  if (argHexColor("color", rgb)) { memcpy(cfg.chaseColor, rgb, 3); settingsMarkDirty(); }
  if (argLongClamped("pixels", 1, MAX_PIXELS, v)) { cfg.chasePixels = (uint16_t)v; settingsMarkDirty(); }
  finishRequest("/pixelchase", sendPixelChasePage);
}

void handleSingleColor() {
  if (argSwitchRequested()) requestMode(MODE_SINGLE_COLOR);

  long v;
  uint8_t rgb[3];
  if (argRGB(rgb)) { memcpy(cfg.singleColor, rgb, 3); g_forceDraw = true; settingsMarkDirty(); }
  if (argLongClamped("pixels", 1, MAX_PIXELS, v)) { cfg.singlePixels = (uint16_t)v; settingsMarkDirty(); }
  finishRequest("/singlecolor", sendSingleColorPage);
}

void handleRoofline() {
  if (argSwitchRequested()) requestMode(MODE_ROOFLINE);
  if (server.hasArg("show") && server.arg("show") == "1") requestMode(MODE_ROOFLINE_SHOW);

  long v;
  if (argLong("source", 0, roofline::SRC_COUNT - 1, v)) { cfg.roofSource = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("cmotion", 0, roofline::CM_COUNT - 1, v)) { cfg.roofColorMotion = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("bmotion", 0, roofline::BM_COUNT - 1, v)) { cfg.roofBrightMotion = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("dir", 0, roofline::DIR_COUNT - 1, v)) { cfg.roofDirection = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("overlay", 0, roofline::OV_COUNT - 1, v)) { cfg.roofOverlay = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("ncolors", 1, roofline::MAX_COLORS, v)) { cfg.roofNumColors = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("dots", 1, 90, v)) { cfg.roofDots = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("gap", 0, 20, v)) { cfg.roofGap = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("spacing", 1, 12, v)) { cfg.roofSpacing = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("speed", 1, 100, v)) { cfg.roofSpeed = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("amount", 0, 100, v)) { cfg.roofAmount = (uint8_t)v; settingsMarkDirty(); }
  if (argLong("dwell", 5, 240, v)) { cfg.roofShowDwellS = (uint8_t)v; settingsMarkDirty(); }
  long on;
  if (argLong("scene", 0, roofline::SCENE_COUNT - 1, v) && argLong("on", 0, 1, on)) {
    uint16_t bit = (uint16_t)(1u << v);
    cfg.roofShowMask = (uint16_t)(on ? (cfg.roofShowMask | bit) : (cfg.roofShowMask & ~bit));
    if (cfg.roofShowMask == 0) cfg.roofShowMask = bit;     // never an empty show
    settingsMarkDirty();
  }
  for (int i = 0; i < roofline::MAX_COLORS; ++i) {
    char name[12];
    snprintf(name, sizeof(name), "color_%d", i);
    uint8_t rgb[3];
    if (argHexColor(name, rgb)) { memcpy(cfg.roofColor[i], rgb, 3); settingsMarkDirty(); }
  }
  finishRequest("/roofline", sendRooflinePage);
}

void handleRandomColorOrgan() {
  if (argSwitchRequested()) requestMode(MODE_RANDOM_COLOR_ORGAN);
  handleBandColorArgs();
  finishRequest("/randomcolororgan", sendRandomColorOrganPage);
}

// ---------------------------------------------------------------- LED mapper API
// Contract kept exactly as v1 (plain-text "OK" / 400 with a message).
void sendIndexError(const char *what, long lo, long hi) {
  char msg[64];
  snprintf(msg, sizeof(msg), "Invalid %s. Must be %ld-%ld", what, lo, hi);
  sendPlain(400, msg);
}

void handlePulse() {
  if (!server.hasArg("index")) { strip->clear(); sendPlain(400, "Missing index parameter"); return; }
  long index;
  strip->clear();
  if (!argLong("index", 0, (long)strip->numPixels() - 1, index)) {
    sendIndexError("index", 0, (long)strip->numPixels() - 1);
    return;
  }
  strip->setPixelColor((uint16_t)index, strip->Color(0, 255, 0));
  stripShow();
  sendPlain(200, "OK");
}

void handleStartMapping() {
  if (!server.hasArg("count")) { sendPlain(400, "Missing count parameter"); return; }
  long count;
  if (!argLong("count", 1, (long)strip->numPixels(), count)) {
    sendIndexError("count", 1, (long)strip->numPixels());
    return;
  }
  mappingStart((int)count);
  sendPlain(200, "OK");
}

void handleLightOn() {
  if (!g_mappingMode) { sendPlain(400, "Not in mapping mode. Call /startmapping first"); return; }
  if (!server.hasArg("index")) { sendPlain(400, "Missing index parameter"); return; }
  long index;
  if (!argLong("index", 0, (long)strip->numPixels() - 1, index)) {
    sendIndexError("index", 0, (long)strip->numPixels() - 1);
    return;
  }
  mappingLightOn((int)index);
  sendPlain(200, "OK");
}

void handleNext() {
  if (!g_mappingMode) { sendPlain(400, "Not in mapping mode"); return; }
  mappingNext();
  sendPlain(200, "OK");
}

void handleStopMapping() {
  if (!g_mappingMode) { sendPlain(400, "Not in mapping mode"); return; }
  mappingStop();
  sendPlain(200, "OK");
}

// ---------------------------------------------------------------- diagnostics
void handleStatus() {
  static char json[1800];
  uint64_t upMs = (uint64_t)(esp_timer_get_time() / 1000LL);
  int n = snprintf(json, sizeof(json),
    "{\"fw\":\"%s\",\"host\":\"%s\",\"uptime_s\":%llu,"
    "\"reset_reason\":\"%s\",\"boots_since_power_on\":%lu,\"abnormal_resets\":%lu,"
    "\"last_abnormal_reset\":\"%s\",\"consecutive_crashes\":%lu,\"safe_mode\":%s,"
    "\"mode\":%u,\"saved_mode\":%u,\"switching\":%s,\"mapping\":%s,"
    "\"heap_free\":%lu,\"heap_min_free\":%lu,\"heap_largest_block\":%lu,\"loop_stack_min_free\":%lu,"
    "\"wifi_connected\":%s,\"rssi\":%d,\"wifi_drops\":%lu,\"wifi_retries\":%lu,"
    "\"audio_running\":%s,\"audio_read_errors\":%lu,\"audio_restarts\":%lu,\"frames\":%lu,"
    "\"loop_max_ms\":%lu,\"pixels\":%u,\"strip_alloc_ok\":%s,\"settings_commit_fails\":%lu,\"bands\":[",
    FW_VERSION, g_hostname, (unsigned long long)(upMs / 1000ULL),
    resetReasonName(g_resetReason), (unsigned long)rtcDiag.bootCount, (unsigned long)rtcDiag.abnormalResets,
    resetReasonName((esp_reset_reason_t)rtcDiag.lastAbnormalReason), (unsigned long)rtcDiag.consecutiveCrashes,
    g_safeMode ? "true" : "false",
    (unsigned)currentMode, (unsigned)cfg.mode, modeSwitching ? "true" : "false", g_mappingMode ? "true" : "false",
    (unsigned long)ESP.getFreeHeap(), (unsigned long)ESP.getMinFreeHeap(), (unsigned long)ESP.getMaxAllocHeap(),
    (unsigned long)uxTaskGetStackHighWaterMark(NULL),
    g_netUp ? "true" : "false", g_netUp ? (int)WiFi.RSSI() : 0, (unsigned long)g_wifiDrops, (unsigned long)g_wifiRetries,
    g_audioEnabled ? "true" : "false", (unsigned long)g_audioErrors, (unsigned long)g_audioRestarts, (unsigned long)g_frames,
    (unsigned long)g_loopMaxMs, (unsigned)strip->numPixels(),
    (strip->numPixels() == cfg.totalPixels) ? "true" : "false", (unsigned long)g_settingsCommitFails);
  // Per-band analyser state: val = log energy of the last frame, mean/sigma =
  // what the auto-EQ normalises against, level = smoothed band level, out =
  // what the renderer got, gated = the sustained-silence rule zeroed the band.
  for (int b = 0; b < dsp::NUM_BANDS && n >= 0 && n < (int)sizeof(json); ++b) {
    float mean, sigma;
    dsp::bandStats(g_bands, b, mean, sigma);
    int m = snprintf(json + n, sizeof(json) - (size_t)n,
      "%s{\"val\":%.4f,\"mean\":%.4f,\"sigma\":%.4f,\"floor\":%.4f,\"level\":%.3f,\"out\":%.3f,\"gated\":%s}",
      b ? "," : "", (double)g_bands.lastVal[b], (double)mean, (double)sigma, (double)g_bands.lastFloor[b],
      (double)g_bands.level[b], (double)g_bands.lastOut[b], g_bands.gated[b] ? "true" : "false");
    n = (m < 0) ? m : n + m;
  }
  if (n >= 0 && n < (int)sizeof(json)) {
    // Band edges in Hz (adaptive mode moves them; fixed mode ignores them).
    int m = snprintf(json + n, sizeof(json) - (size_t)n,
      "],\"band_mode\":\"%s\",\"edges_hz\":[%.0f,%.0f,%.0f,%.0f,%.0f],\"tune_signal_s\":%lu}",
      (cfg.organBandMode == BANDS_ADAPTIVE) ? "adaptive" : "fixed",
      (double)bandtune::edgeHz(g_tune.edge[0]), (double)bandtune::edgeHz(g_tune.edge[1]),
      (double)bandtune::edgeHz(g_tune.edge[2]), (double)bandtune::edgeHz(g_tune.edge[3]),
      (double)bandtune::edgeHz(g_tune.edge[4]), (unsigned long)(g_tune.signalMs / 1000u));
    n = (m < 0) ? m : n + m;
  }
  if (n < 0 || n >= (int)sizeof(json)) {
    sendPlain(500, "status buffer too small");
    return;
  }
  if (!server.hasArg("peek")) g_loopMaxMs = 0;   // worst loop time since the previous (non-peek) /status
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

// The tuner's view of the spectrum, one value per FFT bin (bin k = k x 62.5 Hz):
// spec = rolling average, floor = noise floor, masked = tilted energy above the
// floor that the band edges are solved over. Streamed; nothing is built in RAM.
void handleSpectrum() {
  page.begin("application/json");
  page.printf("{\"bin_hz\":%.3f,\"edges\":[", (double)bandtune::edgeHz(1.0f));
  for (int i = 0; i < bandtune::N_EDGES; ++i) page.printf("%s%.2f", i ? "," : "", (double)g_tune.edge[i]);
  page.printf("],\"signal_s\":%lu,\"spec\":[", (unsigned long)(g_tune.signalMs / 1000u));
  for (int k = 0; k < dsp::N_BINS; ++k) page.printf("%s%.5g", k ? "," : "", (double)g_tune.spec[k]);
  page.print("],\"fast\":[");
  for (int k = 0; k < dsp::N_BINS; ++k) page.printf("%s%.5g", k ? "," : "", (double)g_tune.fast[k]);
  page.print("],\"floor\":[");
  for (int k = 0; k < dsp::N_BINS; ++k) page.printf("%s%.5g", k ? "," : "", (double)g_tune.floor[k]);
  page.print("],\"masked\":[");
  for (int k = 0; k < dsp::N_BINS; ++k) page.printf("%s%.5g", k ? "," : "", (double)bandtune::binEnergy(g_tune, k));
  page.print("]}");
  page.end();
}

// ---------------------------------------------------------------- web OTA
// Protected with HTTP basic auth: user "admin", password OTA_PASSWORD (the same
// secret the Arduino IDE network upload already uses).
bool g_webOtaAuthed = false;
bool g_webOtaOk = false;
bool g_webOtaBegun = false;
bool g_webOtaEnded = false;      // Update.end() succeeded: the new image is armed
bool g_webOtaBadImage = false;

bool otaAuthenticated() {
  return server.authenticate("admin", OTA_PASSWORD);
}

void handleUpdatePage() {
  if (!otaAuthenticated()) { server.requestAuthentication(); return; }
  page.begin();
  page.print("<!DOCTYPE html><html><head><title>OTA Update - vTree-mini</title>"
             "<style>body { font-family: Arial, sans-serif; text-align: center; background: #1a1a1a; color: #fff; padding: 20px; }"
             "h1 { color: #4CAF50; }"
             "form { background: #333; padding: 20px; border-radius: 5px; display: inline-block; }"
             "input[type='file'] { margin: 10px; }"
             "input[type='submit'] { background: #4CAF50; color: white; border: none; padding: 10px 20px; font-size: 16px; cursor: pointer; border-radius: 5px; }"
             ".back-btn { background: #666; color: white; border: none; padding: 10px 20px; margin: 10px; font-size: 16px; cursor: pointer; border-radius: 5px; text-decoration: none; display: inline-block; }"
             "</style></head><body><h1>Firmware Update (OTA)</h1>");
  page.printf("<p>Running firmware %s</p>", FW_VERSION);
  page.print("<form method='POST' action='/update' enctype='multipart/form-data'>"
             "<input type='file' name='update' accept='.bin'><br><br>"
             "<input type='submit' value='Upload Firmware'></form>"
             "<br><a href='/' class='back-btn'>Back to Main</a></body></html>");
  page.end();
}

// Called repeatedly while the POST body arrives.
void handleUpdateUpload() {
  HTTPUpload &upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    g_webOtaOk = false;
    g_webOtaBegun = false;
    g_webOtaEnded = false;
    g_webOtaAuthed = otaAuthenticated();
    if (!g_webOtaAuthed) {
      server.client().stop();   // do not sit here reading a body we will not use
      return;
    }
    Serial.printf("Web OTA start: %s\n", upload.filename.c_str());
    otaPrepare();
    g_webOtaBegun = true;
    g_webOtaOk = Update.begin(UPDATE_SIZE_UNKNOWN);
    if (!g_webOtaOk) Update.printError(Serial);
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (!g_webOtaBegun) return;
    feedLoopWDT();   // the whole upload happens inside one handleClient() call
    g_otaLastActivity = millis();
    if (g_webOtaOk && upload.totalSize == 0) {
      // First chunk: refuse anything that is not an application image.
      // (build\ also contains bootloader.bin and merged.bin; flashing one of
      // those into the app slot would leave a device only USB can rescue.)
      const uint8_t *b = upload.buf;
      bool isApp = upload.currentSize >= 0x24 && b[0] == 0xE9 &&
                   b[0x20] == 0x32 && b[0x21] == 0x54 && b[0x22] == 0xCD && b[0x23] == 0xAB;
      if (!isApp) {
        g_webOtaOk = false;
        g_webOtaBadImage = true;
        Update.abort();
      }
    }
    if (g_webOtaOk && Update.write(upload.buf, upload.currentSize) != upload.currentSize) {
      g_webOtaOk = false;
      Update.printError(Serial);
    }
  } else if (upload.status == UPLOAD_FILE_END) {
    if (g_webOtaOk) {
      g_webOtaOk = Update.end(true);
      g_webOtaEnded = g_webOtaOk;
      if (!g_webOtaOk) Update.printError(Serial);
    } else if (g_webOtaBegun) {
      Update.abort();
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    // Connection dropped: handleUpdateDone() will NOT be called, so finish here.
    if (g_webOtaEnded) {
      // The image was already written and made bootable; only the tail of the
      // request was lost. Reboot into it now rather than at some random later reset.
      g_restartAtMs = millis();
      g_restartPending = true;
    } else if (g_webOtaBegun) {
      Update.abort();
      otaAbortRecover();
    }
    g_webOtaOk = false;
    g_webOtaBegun = false;
    g_webOtaAuthed = false;
  }
}

// Called once after the upload finished (or failed).
void handleUpdateDone() {
  if (!g_webOtaAuthed && !otaAuthenticated()) { server.requestAuthentication(); return; }
  server.sendHeader("Connection", "close");
  if (g_webOtaOk) {
    sendPlain(200, "Update successful. The device is rebooting; reload the main page in ~15 seconds.");
    g_restartAtMs = millis();
    g_restartPending = true;      // the loop restarts 750 ms later, after the response has left
  } else {
    char msg[96];
    snprintf(msg, sizeof(msg), "Update FAILED: %s. The old firmware is still running.",
             g_webOtaBadImage ? "not an application image (upload color_organ.ino.bin)"
                              : g_webOtaBegun ? Update.errorString() : "not started");
    g_webOtaBadImage = false;
    sendPlain(500, msg);
    otaAbortRecover();
  }
  g_webOtaAuthed = false;
  g_webOtaBegun = false;
}

// ---------------------------------------------------------------- bootloader update
// POST /update-bootloader?confirm=FLASH-BOOTLOADER&size=<bytes>&crc=<crc32 hex>
// (multipart file field, same basic auth as /update).
//
// DANGER, by design: the bootloader has no second copy. Losing power during the
// ~0.3 s erase+write leaves a board that only a USB flash can revive. This is a
// rare maintenance operation, so unlike everything else in this file it is
// allowed to malloc (the whole image is held in RAM so flash is only touched
// once the upload is complete and checked) and to write flash from a handler.
#define BOOTLOADER_MAX_BYTES ((size_t)ESP_BOOTLOADER_SIZE)   // up to the partition table
uint8_t *g_blBuf = nullptr;
size_t   g_blLen = 0;
bool     g_blOverflow = false;
bool     g_blAuthed = false;

void bootloaderFreeBuffer() {
  free(g_blBuf);
  g_blBuf = nullptr;
  g_blLen = 0;
}

void handleBootloaderUpload() {
  HTTPUpload &upload = server.upload();
  if (upload.status == UPLOAD_FILE_START) {
    bootloaderFreeBuffer();
    g_blOverflow = false;
    g_blAuthed = otaAuthenticated();
    if (!g_blAuthed) { server.client().stop(); return; }
    g_blBuf = (uint8_t *)malloc(BOOTLOADER_MAX_BYTES);
  } else if (upload.status == UPLOAD_FILE_WRITE) {
    if (g_blBuf == nullptr) return;
    feedLoopWDT();
    if (g_blLen + upload.currentSize > BOOTLOADER_MAX_BYTES) {
      g_blOverflow = true;
    } else {
      memcpy(g_blBuf + g_blLen, upload.buf, upload.currentSize);
      g_blLen += upload.currentSize;
    }
  } else if (upload.status == UPLOAD_FILE_ABORTED) {
    bootloaderFreeBuffer();
    g_blAuthed = false;
  }
}

// Returns nullptr when the image is acceptable, else the reason it is not.
const char *bootloaderCheckImage() {
  if (g_blBuf == nullptr) return "no image received (or out of memory)";
  if (g_blOverflow) return "image larger than the bootloader region";
  if (g_blLen < 0x1000) return "image too small to be a bootloader";
  if (g_blBuf[0] != 0xE9) return "bad image magic";
  if (g_blBuf[12] != 0x05 || g_blBuf[13] != 0x00) return "image is not for the ESP32-C3";
  // An application image has the app-descriptor magic here; a bootloader does not.
  if (g_blBuf[0x20] == 0x32 && g_blBuf[0x21] == 0x54 && g_blBuf[0x22] == 0xCD && g_blBuf[0x23] == 0xAB) {
    return "this is an application image, not a bootloader";
  }
  if (!server.hasArg("confirm") || server.arg("confirm") != "FLASH-BOOTLOADER") return "missing confirm=FLASH-BOOTLOADER";
  long size;
  if (!argLong("size", 1, (long)BOOTLOADER_MAX_BYTES, size) || (size_t)size != g_blLen) return "size does not match what was received";
  String crcArg = server.arg("crc");
  char *end = nullptr;
  unsigned long want = strtoul(crcArg.c_str(), &end, 16);
  if (crcArg.length() == 0 || *end != '\0') return "missing crc";
  if ((uint32_t)want != esp_rom_crc32_le(0, g_blBuf, g_blLen)) return "crc mismatch - upload was corrupted";
  return nullptr;
}

// Erase, write and read back. Returns true only if flash now equals the buffer.
bool bootloaderWriteOnce(const esp_partition_t *part) {
  const size_t eraseLen = (g_blLen + 0xFFFu) & ~(size_t)0xFFFu;
  if (esp_partition_erase_range(part, 0, eraseLen) != ESP_OK) return false;
  if (esp_partition_write(part, 0, g_blBuf, g_blLen) != ESP_OK) return false;
  uint8_t chunk[128];
  for (size_t off = 0; off < g_blLen; off += sizeof(chunk)) {
    size_t n = (g_blLen - off < sizeof(chunk)) ? (g_blLen - off) : sizeof(chunk);
    if (esp_partition_read(part, off, chunk, n) != ESP_OK) return false;
    if (memcmp(chunk, g_blBuf + off, n) != 0) return false;
  }
  return true;
}

void handleBootloaderDone() {
  if (!g_blAuthed && !otaAuthenticated()) { server.requestAuthentication(); return; }
  g_blAuthed = false;
  const char *problem = bootloaderCheckImage();
  if (problem != nullptr) {
    char msg[120];
    snprintf(msg, sizeof(msg), "Bootloader NOT touched: %s.", problem);
    bootloaderFreeBuffer();
    sendPlain(400, msg);
    return;
  }

  const esp_partition_t *part = nullptr;
  if (esp_partition_register_external(nullptr, ESP_PRIMARY_BOOTLOADER_OFFSET, ESP_BOOTLOADER_SIZE, "PrimaryBTLDR",
                                      ESP_PARTITION_TYPE_BOOTLOADER, ESP_PARTITION_SUBTYPE_BOOTLOADER_PRIMARY,
                                      &part) != ESP_OK || part == nullptr) {
    bootloaderFreeBuffer();
    sendPlain(500, "Bootloader NOT touched: could not open the bootloader region.");
    return;
  }

  otaPrepare();                 // mic off, LEDs off, settings flushed
  // The flash driver aborts (panics) on any write below the partition table
  // unless this guard is lifted. It is lifted only around this one write.
  esp_flash_set_dangerous_write_protection(esp_flash_default_chip, false);
  bool ok = false;
  for (int attempt = 0; attempt < 3 && !ok; ++attempt) {
    feedLoopWDT();
    ok = bootloaderWriteOnce(part);
  }
  esp_flash_set_dangerous_write_protection(esp_flash_default_chip, true);
  uint32_t verifiedLen = 0;
  bool imageValid = ok && (esp_image_verify_bootloader(&verifiedLen) == ESP_OK);
  esp_partition_deregister_external(part);
  bootloaderFreeBuffer();

  server.sendHeader("Connection", "close");
  if (ok && imageValid) {
    sendPlain(200, "Bootloader written and verified. Rebooting.");
    g_restartAtMs = millis();
    g_restartPending = true;
  } else {
    // Stay up: while this firmware keeps running the upload can be retried.
    sendPlain(500, ok ? "Bootloader written but FAILED image verification. DO NOT power-cycle; upload a good bootloader now."
                      : "Bootloader write FAILED after 3 attempts. DO NOT power-cycle; retry the upload now.");
    otaAbortRecover();
  }
}

// GET /bootloader-info?len=<bytes>  ->  CRC32 of the first <bytes> of the
// bootloader as it sits in flash right now (read-only; compare with the file).
void handleBootloaderInfo() {
  long len;
  if (!argLong("len", 1, (long)BOOTLOADER_MAX_BYTES, len)) { sendPlain(400, "len=1..32768 required"); return; }
  uint32_t crc = 0;
  uint8_t chunk[128];
  for (long off = 0; off < len; off += (long)sizeof(chunk)) {
    size_t n = (len - off < (long)sizeof(chunk)) ? (size_t)(len - off) : sizeof(chunk);
    if (esp_flash_read(esp_flash_default_chip, chunk, (uint32_t)(ESP_PRIMARY_BOOTLOADER_OFFSET + off), n) != ESP_OK) {
      sendPlain(500, "flash read failed");
      return;
    }
    crc = esp_rom_crc32_le(crc, chunk, n);
  }
  uint32_t imageLen = 0;
  bool valid = (esp_image_verify_bootloader(&imageLen) == ESP_OK);
  char msg[96];
  snprintf(msg, sizeof(msg), "{\"len\":%ld,\"crc\":\"%08lx\",\"image_valid\":%s,\"image_len\":%lu}",
           len, (unsigned long)crc, valid ? "true" : "false", (unsigned long)imageLen);
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", msg);
}

void handleNotFound() {
  sendPlain(404, "Not found");
}

void setupWebServer() {
  server.on("/", handleRoot);
  server.on("/off", handleOff);
  server.on("/colororgan", handleColorOrgan);
  server.on("/cycler", handleCycler);
  server.on("/pixelchase", handlePixelChase);
  server.on("/singlecolor", handleSingleColor);
  server.on("/randomcolororgan", handleRandomColorOrgan);
  server.on("/roofline", handleRoofline);
  server.on("/status", handleStatus);
  server.on("/spectrum", handleSpectrum);

  // LED mapper API
  server.on("/pulse", handlePulse);
  server.on("/startmapping", handleStartMapping);
  server.on("/lighton", handleLightOn);
  server.on("/next", handleNext);
  server.on("/stopmapping", handleStopMapping);

  server.on("/update", HTTP_GET, handleUpdatePage);
  server.on("/update", HTTP_POST, handleUpdateDone, handleUpdateUpload);
  server.on("/update-bootloader", HTTP_POST, handleBootloaderDone, handleBootloaderUpload);
  server.on("/bootloader-info", HTTP_GET, handleBootloaderInfo);
  server.onNotFound(handleNotFound);

  server.enableDelay(false);   // the main loop does its own 1 ms yield
  server.begin();
}
