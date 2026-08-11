#include <pebble.h>

// NOTE: <math.h> is deliberately NOT included. On this device, calls to
// sinf/cosf/tanf/acosf fault (confirmed: the app faulted between the
// "tm ok" and "eqtime/decl done" breadcrumbs, a block containing
// nothing but those calls). Pebble ships its own integer trig lookup
// table for exactly this reason, so all trig below goes through
// sin_lookup()/cos_lookup(), with acos and sqrt implemented locally
// from plain arithmetic. Plain float +-*/ is fine; only libm is not.

#define LOCAL_PI 3.14159265f

// ---------------------------------------------------------------------
// Persistent storage keys (last-known location)
// ---------------------------------------------------------------------
#define PERSIST_KEY_LAT 100
#define PERSIST_KEY_LON 101

// ---------------------------------------------------------------------
// AppMessage keys.
//
// Plain integers, matched by hand in src/pkjs/index.js. PebbleKit JS
// accepts string-integer keys ("0", "1") without them being declared,
// which avoids depending on messageKeys -> MESSAGE_KEY_* generation.
// ---------------------------------------------------------------------
#define APPKEY_LATITUDE 0
#define APPKEY_LONGITUDE 1

// ---------------------------------------------------------------------
// Window & layers
// ---------------------------------------------------------------------
static Window *s_main_window;

static Layer *s_battery_layer;
static TextLayer *s_bpm_value_layer;
static TextLayer *s_bpm_label_layer;
static TextLayer *s_steps_value_layer;
static TextLayer *s_steps_label_layer;
static TextLayer *s_time_layer;
static TextLayer *s_day_layer;
static TextLayer *s_date_layer;
static TextLayer *s_sunrise_layer;
static TextLayer *s_sunset_layer;
static Layer *s_sun_bar_layer;

// Custom font handle. Unlike system fonts, a loaded custom font must be
// explicitly unloaded again in the window's unload handler.
static GFont s_time_font;

// ---------------------------------------------------------------------
// State
// ---------------------------------------------------------------------
static int s_battery_percent = 100;

// Sunrise/sunset as minutes since local midnight.
// -1 = unknown, -2 = sun never rises today, -3 = sun never sets today
static int s_sunrise_min = -1;
static int s_sunset_min = -1;

// Last known location. 1000 is an "unknown" sentinel (outside valid range).
static float s_lat = 1000.0f;
static float s_lon = 1000.0f;

static char s_bpm_buffer[8];
static char s_steps_buffer[12];
static char s_time_buffer[16];
static char s_day_buffer[16];
static char s_date_buffer[16];
static char s_sunrise_buffer[12];
static char s_sunset_buffer[12];

// ---------------------------------------------------------------------
// Solar calculation
//
// NOAA/Spencer approximate solar position formulas, in single precision.
// Pebble uses software floating point and the docs warn that pulling in
// double-returning functions significantly increases binary size; floats
// are far more than accurate enough for minute-resolution sun times.
//
// The UTC offset comes from tm_gmtoff (a Pebble field on struct tm,
// "seconds east of UTC") rather than diffing localtime() against
// gmtime(). One documented field instead of two calls plus a
// day-boundary correction means much less to go wrong.
// ---------------------------------------------------------------------

// --- Math helpers, built on Pebble's integer trig table ---------------
//
// sin_lookup/cos_lookup take an angle where 0x10000 == 2*PI and return
// a value scaled by TRIG_MAX_RATIO. These wrappers present a normal
// radians-in / float-out interface.

static float rad_sin(float radians) {
  int32_t angle = (int32_t)(radians * (float)TRIG_MAX_ANGLE / (2.0f * LOCAL_PI));
  return (float)sin_lookup(angle) / (float)TRIG_MAX_RATIO;
}

static float rad_cos(float radians) {
  int32_t angle = (int32_t)(radians * (float)TRIG_MAX_ANGLE / (2.0f * LOCAL_PI));
  return (float)cos_lookup(angle) / (float)TRIG_MAX_RATIO;
}

// Newton-Raphson square root; avoids pulling in libm's sqrtf.
static float local_sqrt(float x) {
  if (x <= 0.0f) {
    return 0.0f;
  }
  float guess = (x >= 1.0f) ? x : 1.0f;
  for (int i = 0; i < 20; i++) {
    guess = 0.5f * (guess + x / guess);
  }
  return guess;
}

// Abramowitz & Stegun style polynomial approximation of acos, accurate
// to about 7e-5 radians - far finer than the one-minute resolution we
// display, and it uses only multiply/add plus the sqrt above.
static float local_acos(float x) {
  bool negative = (x < 0.0f);
  if (negative) {
    x = -x;
  }
  if (x > 1.0f) {
    x = 1.0f;
  }
  float r = ((-0.0187293f * x + 0.0742610f) * x - 0.2121144f) * x + 1.5707288f;
  r = r * local_sqrt(1.0f - x);
  return negative ? (LOCAL_PI - r) : r;
}

// True only for a real, usable coordinate pair. The original check was
// one-sided (s_lat > 999), so negative garbage restored from persistent
// storage passed straight through into the trig below.
static bool location_is_valid(void) {
  return s_lat >= -90.0f && s_lat <= 90.0f
      && s_lon >= -180.0f && s_lon <= 180.0f;
}

static void calculate_sun_times(void) {
  if (!location_is_valid()) {
    APP_LOG(APP_LOG_LEVEL_INFO, "No valid location; skipping sun calc");
    return;
  }

  time_t now = time(NULL);
  struct tm *local_tm = localtime(&now);
  if (!local_tm) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "sun calc: localtime returned NULL");
    return;
  }

  int offset_minutes = (int)(local_tm->tm_gmtoff / 60);
  int n = local_tm->tm_yday + 1; // 1-based day of year

  float gamma = 2.0f * LOCAL_PI / 365.0f * (n - 1);

  // Equation of time, in minutes.
  float eqtime = 229.18f * (0.000075f
      + 0.001868f * rad_cos(gamma)
      - 0.032077f * rad_sin(gamma)
      - 0.014615f * rad_cos(2.0f * gamma)
      - 0.040849f * rad_sin(2.0f * gamma));

  // Solar declination, in radians.
  float decl = 0.006918f
      - 0.399912f * rad_cos(gamma)
      + 0.070257f * rad_sin(gamma)
      - 0.006758f * rad_cos(2.0f * gamma)
      + 0.000907f * rad_sin(2.0f * gamma)
      - 0.002697f * rad_cos(3.0f * gamma)
      + 0.00148f * rad_sin(3.0f * gamma);

  float lat_rad = s_lat * LOCAL_PI / 180.0f;
  // 90.833 deg accounts for refraction and the sun's apparent radius.
  float zenith_rad = 90.833f * LOCAL_PI / 180.0f;

  float cos_lat = rad_cos(lat_rad);
  float cos_decl = rad_cos(decl);

  // Guard every divisor: at the poles cos_lat approaches zero.
  if (cos_lat > -0.000001f && cos_lat < 0.000001f) {
    return;
  }
  if (cos_decl > -0.000001f && cos_decl < 0.000001f) {
    return;
  }

  float tan_lat = rad_sin(lat_rad) / cos_lat;
  float tan_decl = rad_sin(decl) / cos_decl;

  float cos_ha = (rad_cos(zenith_rad) / (cos_lat * cos_decl))
      - (tan_lat * tan_decl);

  if (cos_ha > 1.0f) {
    s_sunrise_min = -2; // Polar night
    s_sunset_min = -2;
    return;
  } else if (cos_ha < -1.0f) {
    s_sunrise_min = -3; // Midnight sun
    s_sunset_min = -3;
    return;
  }

  float ha = local_acos(cos_ha) * 180.0f / LOCAL_PI; // hour angle, degrees

  int sunrise_local = (int)(720.0f - 4.0f * (s_lon + ha) - eqtime + offset_minutes + 0.5f);
  int sunset_local  = (int)(720.0f - 4.0f * (s_lon - ha) - eqtime + offset_minutes + 0.5f);

  s_sunrise_min = ((sunrise_local % 1440) + 1440) % 1440;
  s_sunset_min  = ((sunset_local % 1440) + 1440) % 1440;

  APP_LOG(APP_LOG_LEVEL_INFO, "Sun: rise %d min, set %d min, tz offset %d min",
          s_sunrise_min, s_sunset_min, offset_minutes);
}

static void format_minutes(int minutes, char *buf, size_t len) {
  if (minutes == -2) {
    snprintf(buf, len, "no rise");
    return;
  }
  if (minutes == -3) {
    snprintf(buf, len, "no set");
    return;
  }
  if (minutes < 0) {
    // Distinct from a real time, so it's obvious at a glance whether
    // the phone ever delivered a location.
    snprintf(buf, len, "no GPS");
    return;
  }
  int h24 = minutes / 60;
  int m = minutes % 60;
  int h12 = h24 % 12;
  if (h12 == 0) {
    h12 = 12;
  }
  snprintf(buf, len, "%d:%02d%s", h12, m, (h24 < 12) ? "AM" : "PM");
}

static void refresh_sun_display(void) {
  format_minutes(s_sunrise_min, s_sunrise_buffer, sizeof(s_sunrise_buffer));
  format_minutes(s_sunset_min, s_sunset_buffer, sizeof(s_sunset_buffer));
  if (s_sunrise_layer) {
    text_layer_set_text(s_sunrise_layer, s_sunrise_buffer);
  }
  if (s_sunset_layer) {
    text_layer_set_text(s_sunset_layer, s_sunset_buffer);
  }
  if (s_sun_bar_layer) {
    layer_mark_dirty(s_sun_bar_layer);
  }
}

// ---------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------
// Borderless: just a plain filled portion, flush to the very top edge
// so no vertical space is wasted on a frame.
static void battery_update_proc(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);

  graphics_context_set_fill_color(ctx, GColorWhite);
  graphics_fill_rect(ctx, bounds, 0, GCornerNone);

  int fill_w = (bounds.size.w * s_battery_percent) / 100;
  if (fill_w < 0) {
    fill_w = 0;
  }
  if (fill_w > bounds.size.w) {
    fill_w = bounds.size.w;
  }
  graphics_context_set_fill_color(ctx, GColorBlack);
  graphics_fill_rect(ctx,
      GRect(bounds.origin.x, bounds.origin.y, fill_w, bounds.size.h),
      0, GCornerNone);
}

// Is the given minute-of-day during night? Written as one predicate so
// the bar fill and the marker's colour inversion can never disagree.
static bool is_night_at_minute(int minute) {
  if (s_sunrise_min == -2) {
    return true;   // Polar night: dark all day.
  }
  if (s_sunrise_min < 0 || s_sunset_min < 0) {
    return false;  // Midnight sun, or no location yet: leave it light.
  }
  if (s_sunrise_min <= s_sunset_min) {
    return (minute < s_sunrise_min) || (minute >= s_sunset_min);
  }
  // Sunset before sunrise in local clock terms (very high latitudes).
  return (minute >= s_sunset_min) && (minute < s_sunrise_min);
}

// Black fills the NIGHT portions; white is daylight. The bar spans the
// full screen width, edge to edge, so x maps directly to time of day:
// x == 0 is midnight, x == w is the following midnight.
static void sun_bar_update_proc(Layer *layer, GContext *ctx) {
  GRect bounds = layer_get_bounds(layer);
  int w = bounds.size.w;
  int h = bounds.size.h;

  // --- Background: one vertical line per column ---
  // Column-wise rather than two rectangles, so the wrap-around and
  // polar cases all fall out of the same predicate above.
  graphics_context_set_fill_color(ctx, GColorWhite);
  graphics_fill_rect(ctx, bounds, 0, GCornerNone);

  graphics_context_set_stroke_color(ctx, GColorBlack);
  for (int x = 0; x < w; x++) {
    int minute = (x * 1440) / w;
    if (is_night_at_minute(minute)) {
      graphics_draw_line(ctx,
          GPoint(bounds.origin.x + x, bounds.origin.y),
          GPoint(bounds.origin.x + x, bounds.origin.y + h - 1));
    }
  }

  // --- Current-time marker: a vertical diamond that inverts whatever
  // it sits on top of, so it stays visible over both day and night. ---
  time_t now = time(NULL);
  struct tm *t = localtime(&now);
  if (!t) {
    return;
  }
  int now_minute = t->tm_hour * 60 + t->tm_min;

  int center_x = (now_minute * w) / 1440;
  int half_h = h / 2;
  int half_w = 5;               // narrower than tall => vertical diamond
  int center_y = bounds.origin.y + half_h;

  for (int dy = -half_h; dy <= half_h; dy++) {
    int ady = (dy < 0) ? -dy : dy;
    // Taper the row width linearly toward the points.
    int row_half_w = (half_w * (half_h - ady)) / (half_h > 0 ? half_h : 1);

    int y = center_y + dy;
    if (y < bounds.origin.y || y > bounds.origin.y + h - 1) {
      continue;
    }

    for (int dx = -row_half_w; dx <= row_half_w; dx++) {
      // Wrap horizontally so the marker splits across both edges at
      // midnight instead of being clipped off.
      int x = ((center_x + dx) % w + w) % w;

      int minute = (x * 1440) / w;
      // Invert: draw white over night, black over day.
      graphics_context_set_stroke_color(ctx,
          is_night_at_minute(minute) ? GColorWhite : GColorBlack);
      graphics_draw_pixel(ctx, GPoint(bounds.origin.x + x, y));
    }
  }
}

// ---------------------------------------------------------------------
// Updates
// ---------------------------------------------------------------------
static void update_time(void) {
  time_t temp = time(NULL);
  struct tm *tick_time = localtime(&temp);
  if (!tick_time) {
    return;
  }

  // Always 12-hour, zero-padded, e.g. "06:15 PM".
  strftime(s_time_buffer, sizeof(s_time_buffer), "%I:%M %p", tick_time);
  text_layer_set_text(s_time_layer, s_time_buffer);

  strftime(s_day_buffer, sizeof(s_day_buffer), "%A", tick_time);
  text_layer_set_text(s_day_layer, s_day_buffer);

  strftime(s_date_buffer, sizeof(s_date_buffer), "%Y-%m-%d", tick_time);
  text_layer_set_text(s_date_layer, s_date_buffer);
}

static void update_health(void) {
#if defined(PBL_HEALTH)
  time_t start = time_start_of_today();
  time_t end = time(NULL);

  HealthServiceAccessibilityMask steps_mask =
      health_service_metric_accessible(HealthMetricStepCount, start, end);

  if (steps_mask & HealthServiceAccessibilityMaskAvailable) {
    snprintf(s_steps_buffer, sizeof(s_steps_buffer), "%d",
             (int)health_service_sum_today(HealthMetricStepCount));
  } else {
    snprintf(s_steps_buffer, sizeof(s_steps_buffer), "--");
  }

  HealthServiceAccessibilityMask hr_mask =
      health_service_metric_accessible(HealthMetricHeartRateBPM, end, end);

  int bpm = 0;
  if (hr_mask & HealthServiceAccessibilityMaskAvailable) {
    bpm = (int)health_service_peek_current_value(HealthMetricHeartRateBPM);
  }
  if (bpm > 0) {
    snprintf(s_bpm_buffer, sizeof(s_bpm_buffer), "%d", bpm);
  } else {
    snprintf(s_bpm_buffer, sizeof(s_bpm_buffer), "--");
  }
#else
  snprintf(s_steps_buffer, sizeof(s_steps_buffer), "--");
  snprintf(s_bpm_buffer, sizeof(s_bpm_buffer), "--");
#endif

  text_layer_set_text(s_steps_value_layer, s_steps_buffer);
  text_layer_set_text(s_bpm_value_layer, s_bpm_buffer);
}

#if defined(PBL_HEALTH)
static void health_handler(HealthEventType event, void *context) {
  if (event == HealthEventMovementUpdate
      || event == HealthEventHeartRateUpdate
      || event == HealthEventSignificantUpdate) {
    update_health();
  }
}
#endif

static void battery_handler(BatteryChargeState state) {
  s_battery_percent = state.charge_percent;
  if (s_battery_layer) {
    layer_mark_dirty(s_battery_layer);
  }
}

static void tick_handler(struct tm *tick_time, TimeUnits units_changed) {
  update_time();
  update_health();

  // The marker tracks the current minute, so the bar needs a repaint
  // every tick even when the sun times themselves haven't changed.
  if (s_sun_bar_layer) {
    layer_mark_dirty(s_sun_bar_layer);
  }

  if (units_changed & DAY_UNIT) {
    calculate_sun_times();
    refresh_sun_display();
  }
}

// ---------------------------------------------------------------------
// AppMessage
// ---------------------------------------------------------------------
static void inbox_received_callback(DictionaryIterator *iterator, void *context) {
  APP_LOG(APP_LOG_LEVEL_INFO, "AppMessage received");

  Tuple *lat_tuple = dict_find(iterator, APPKEY_LATITUDE);
  Tuple *lon_tuple = dict_find(iterator, APPKEY_LONGITUDE);

  if (lat_tuple && lon_tuple) {
    int32_t lat_i = lat_tuple->value->int32;
    int32_t lon_i = lon_tuple->value->int32;

    s_lat = (float)lat_i / 1000000.0f;
    s_lon = (float)lon_i / 1000000.0f;

    APP_LOG(APP_LOG_LEVEL_INFO, "Location received: %d, %d (millionths)",
            (int)lat_i, (int)lon_i);

    if (!location_is_valid()) {
      // Don't persist nonsense - that's what poisoned the startup path.
      APP_LOG(APP_LOG_LEVEL_ERROR, "Received location out of range; ignoring");
      s_lat = 1000.0f;
      s_lon = 1000.0f;
      return;
    }

    persist_write_int(PERSIST_KEY_LAT, lat_i);
    persist_write_int(PERSIST_KEY_LON, lon_i);

    calculate_sun_times();
    refresh_sun_display();
  } else {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Message had no lat/lon keys");
  }
}

static void inbox_dropped_callback(AppMessageResult reason, void *context) {
  APP_LOG(APP_LOG_LEVEL_ERROR, "Message dropped: %d", (int)reason);
}

static void outbox_failed_callback(DictionaryIterator *iterator,
                                    AppMessageResult reason, void *context) {
  APP_LOG(APP_LOG_LEVEL_ERROR, "Outbox send failed: %d", (int)reason);
}

static void outbox_sent_callback(DictionaryIterator *iterator, void *context) {
  APP_LOG(APP_LOG_LEVEL_INFO, "Outbox send success");
}

// ---------------------------------------------------------------------
// Window lifecycle
// ---------------------------------------------------------------------
static TextLayer* make_text_layer(Layer *parent, GRect frame,
                                   const char *font_key, GTextAlignment align) {
  TextLayer *layer = text_layer_create(frame);
  text_layer_set_background_color(layer, GColorClear);
  text_layer_set_text_color(layer, GColorBlack);
  text_layer_set_font(layer, fonts_get_system_font(font_key));
  text_layer_set_text_alignment(layer, align);
  layer_add_child(parent, text_layer_get_layer(layer));
  return layer;
}

static void main_window_load(Window *window) {
  Layer *window_layer = window_get_root_layer(window);
  GRect bounds = layer_get_bounds(window_layer);
  int w = bounds.size.w;
  int h = bounds.size.h;
  int half = w / 2 - 4;

  // Load the custom time font once and keep it for the app's lifetime.
  s_time_font = fonts_load_custom_font(
      resource_get_handle(RESOURCE_ID_FONT_BEBAS_62));

  // --- Battery bar: flush to the very top edge, full width ---
  int battery_h = 10;
  s_battery_layer = layer_create(GRect(0, 0, w, battery_h));
  layer_set_update_proc(s_battery_layer, battery_update_proc);
  layer_add_child(window_layer, s_battery_layer);

  // --- Heart rate (left) / steps (right) ---
  int stat_y = battery_h + 2;
  int value_h = 32;
  int label_h = 22;

  s_bpm_value_layer = make_text_layer(window_layer,
      GRect(4, stat_y, half, value_h), FONT_KEY_GOTHIC_28_BOLD, GTextAlignmentLeft);
  s_bpm_label_layer = make_text_layer(window_layer,
      GRect(4, stat_y + value_h, half, label_h), FONT_KEY_GOTHIC_18_BOLD, GTextAlignmentLeft);
  text_layer_set_text(s_bpm_label_layer, "BPM");

  s_steps_value_layer = make_text_layer(window_layer,
      GRect(w / 2, stat_y, half, value_h), FONT_KEY_GOTHIC_28_BOLD, GTextAlignmentRight);
  s_steps_label_layer = make_text_layer(window_layer,
      GRect(w / 2, stat_y + value_h, half, label_h), FONT_KEY_GOTHIC_18_BOLD, GTextAlignmentRight);
  text_layer_set_text(s_steps_label_layer, "steps");

  // --- Time (Bebas, full width, extra vertical room) ---
  int time_y = stat_y + value_h + label_h;
  int time_h = 68;
  s_time_layer = text_layer_create(GRect(0, time_y, w, time_h));
  text_layer_set_background_color(s_time_layer, GColorClear);
  text_layer_set_text_color(s_time_layer, GColorBlack);
  text_layer_set_font(s_time_layer, s_time_font);
  text_layer_set_text_alignment(s_time_layer, GTextAlignmentCenter);
  layer_add_child(window_layer, text_layer_get_layer(s_time_layer));

  // --- Day of week ---
  int day_y = time_y + time_h;
  int day_h = 30;
  s_day_layer = make_text_layer(window_layer,
      GRect(0, day_y, w, day_h), FONT_KEY_GOTHIC_28_BOLD, GTextAlignmentCenter);

  // --- Date (ISO 8601) ---
  int date_y = day_y + day_h;
  int date_h = 24;
  s_date_layer = make_text_layer(window_layer,
      GRect(0, date_y, w, date_h), FONT_KEY_GOTHIC_24_BOLD, GTextAlignmentCenter);

  // --- Day/night bar: full bleed to the bottom and both edges ---
  int bar_h = 16;
  int bar_y = h - bar_h;

  // --- Sunrise/sunset labels, sitting directly above the bar ---
  int sun_label_h = 24;
  int sun_label_y = bar_y - sun_label_h;

  s_sunrise_layer = make_text_layer(window_layer,
      GRect(4, sun_label_y, half, sun_label_h), FONT_KEY_GOTHIC_18_BOLD, GTextAlignmentLeft);
  s_sunset_layer = make_text_layer(window_layer,
      GRect(w / 2, sun_label_y, half, sun_label_h), FONT_KEY_GOTHIC_18_BOLD, GTextAlignmentRight);

  s_sun_bar_layer = layer_create(GRect(0, bar_y, w, bar_h));
  layer_set_update_proc(s_sun_bar_layer, sun_bar_update_proc);
  layer_add_child(window_layer, s_sun_bar_layer);

  // Populate immediately so nothing renders blank on first paint.
  update_time();
  update_health();
  refresh_sun_display();
}

static void main_window_unload(Window *window) {
  layer_destroy(s_battery_layer);
  text_layer_destroy(s_bpm_value_layer);
  text_layer_destroy(s_bpm_label_layer);
  text_layer_destroy(s_steps_value_layer);
  text_layer_destroy(s_steps_label_layer);
  text_layer_destroy(s_time_layer);
  text_layer_destroy(s_day_layer);
  text_layer_destroy(s_date_layer);
  text_layer_destroy(s_sunrise_layer);
  text_layer_destroy(s_sunset_layer);
  s_sunrise_layer = NULL;
  s_sunset_layer = NULL;
  layer_destroy(s_sun_bar_layer);
  s_sun_bar_layer = NULL;
  s_battery_layer = NULL;

  // Custom fonts are not reference-counted by the system the way
  // fonts_get_system_font() results are; this one has to be released.
  fonts_unload_custom_font(s_time_font);
  s_time_font = NULL;
}

// ---------------------------------------------------------------------
// App lifecycle
// ---------------------------------------------------------------------
static void init(void) {
  // Restore last-known location so the sun bar is correct immediately.
  if (persist_exists(PERSIST_KEY_LAT) && persist_exists(PERSIST_KEY_LON)) {
    s_lat = (float)persist_read_int(PERSIST_KEY_LAT) / 1000000.0f;
    s_lon = (float)persist_read_int(PERSIST_KEY_LON) / 1000000.0f;
    APP_LOG(APP_LOG_LEVEL_INFO, "Restored saved location");

    if (location_is_valid()) {
      calculate_sun_times();
    } else {
      // Stored value is out of range - drop it rather than trust it,
      // so a bad write can't wedge the watchface on every launch.
      APP_LOG(APP_LOG_LEVEL_ERROR, "Saved location invalid; discarding");
      persist_delete(PERSIST_KEY_LAT);
      persist_delete(PERSIST_KEY_LON);
      s_lat = 1000.0f;
      s_lon = 1000.0f;
    }
  } else {
    APP_LOG(APP_LOG_LEVEL_INFO, "No saved location; waiting on phone");
  }

  s_main_window = window_create();
  window_set_background_color(s_main_window, GColorWhite);
  window_set_window_handlers(s_main_window, (WindowHandlers) {
    .load = main_window_load,
    .unload = main_window_unload
  });
  window_stack_push(s_main_window, true);

  battery_state_service_subscribe(battery_handler);
  battery_handler(battery_state_service_peek());

  tick_timer_service_subscribe(MINUTE_UNIT, tick_handler);

#if defined(PBL_HEALTH)
  if (!health_service_events_subscribe(health_handler, NULL)) {
    APP_LOG(APP_LOG_LEVEL_ERROR, "Health service not available");
  }
#endif

  // Register callbacks BEFORE opening AppMessage so nothing is missed.
  app_message_register_inbox_received(inbox_received_callback);
  app_message_register_inbox_dropped(inbox_dropped_callback);
  app_message_register_outbox_failed(outbox_failed_callback);
  app_message_register_outbox_sent(outbox_sent_callback);

  // Small fixed buffers - we only ever receive two integers.
  app_message_open(128, 128);
}

static void deinit(void) {
#if defined(PBL_HEALTH)
  // Docs require resetting the HRM sample period on exit.
  health_service_set_heart_rate_sample_period(0);
  health_service_events_unsubscribe();
#endif
  tick_timer_service_unsubscribe();
  battery_state_service_unsubscribe();
  window_destroy(s_main_window);
}

int main(void) {
  init();
  app_event_loop();
  deinit();
}
