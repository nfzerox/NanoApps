/*
 * Status Icon: the smallest client of the status-bar icon API (hb_statusicon.h).
 *
 * It draws an anti-aliased dot into an 8-bit mask, registers it, and lets you show
 * and hide it with one button. Look at the status bar on the Home screen and in
 * Settings: the dot sits next to the stock icons and takes on each bar's own colours
 * and shadow, so you only ever supply the shape.
 *
 * The API has no app-exit notification yet, so the dot stays in the bar until you
 * hide it. Tap "Hide dot" before leaving (the icon is removed when the device
 * restarts either way).
 */
#include "hb_sdk.h"
#include "hb_statusicon.h"
#include "lvgl/lvgl.h"

#define DOT 8                       /* the mask is DOT x DOT pixels */

static const hb_statusicon_api_t *s_sb;
static int s_id = -1;
static int s_shown;
static lv_obj_t *s_status, *s_btn_label;

/* A filled circle that fills the mask, anti-aliased with 4x4 supersampling. */
static void make_dot(uint8_t mask[DOT * DOT])
{
    const int r2 = (DOT * 4) * (DOT * 4);          /* (radius in quarter pixels)^2 */
    for (int y = 0; y < DOT; y++)
        for (int x = 0; x < DOT; x++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++)
                for (int sx = 0; sx < 4; sx++) {
                    int dx = (x * 4 + sx) * 2 + 1 - DOT * 4;   /* distance from the centre, */
                    int dy = (y * 4 + sy) * 2 + 1 - DOT * 4;   /* in eighth pixels */
                    if (dx * dx + dy * dy <= r2) hits++;
                }
            mask[y * DOT + x] = (uint8_t)(hits * 255 / 16);
        }
}

static void update(void)
{
    if (!s_sb)
        lv_label_set_text(s_status, "The status-bar icon API is not available.\n"
                                    "Update the resident.");
    else
        lv_label_set_text(s_status, s_shown ? "The dot is in the status bar.\n"
                                              "Press Home to see it there."
                                            : "The dot is hidden.");
    lv_label_set_text(s_btn_label, s_shown ? "Hide dot" : "Show dot");
}

static void on_toggle(lv_event_t *e)
{
    (void)e;
    if (!s_sb || s_id < 0)
        return;
    s_shown = !s_shown;
    s_sb->set_visible(s_id, s_shown);
    hb_trace_log("SBEXAMPL", (uint32_t)s_id, (uint32_t)s_shown);
    update();
}

HB_APP_ENTRY(payload_entry)
{
    lv_obj_t *scr, *title, *btn;
    uint8_t mask[DOT * DOT];

    hb_trace_init();
    s_sb = hb_statusicon();
    if (s_sb) {
        make_dot(mask);
        s_id = s_sb->add(mask, DOT, DOT);
        if (s_id >= 0) {
            s_sb->set_visible(s_id, 1);
            s_shown = 1;
        }
    }
    hb_trace_log("SBEXAMPL", (uint32_t)s_id, 0);

    scr = lv_screen_active();
    lv_obj_set_style_bg_color(scr, lv_color_hex(0x0b1020), 0);
    lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);

    title = lv_label_create(scr);
    lv_label_set_text(title, "Status Icon");
    lv_obj_set_style_text_font(title, &lv_font_montserrat_24, 0);
    lv_obj_set_style_text_color(title, lv_color_hex(0xffffff), 0);
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 14);

    s_status = lv_label_create(scr);
    lv_obj_set_width(s_status, 216);
    lv_obj_set_pos(s_status, 12, 70);
    lv_obj_set_style_text_font(s_status, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_status, lv_color_hex(0xa5f3fc), 0);

    btn = lv_button_create(scr);
    lv_obj_set_size(btn, 216, 48);
    lv_obj_set_pos(btn, 12, 150);
    lv_obj_set_style_bg_color(btn, lv_color_hex(0x4338ca), 0);
    lv_obj_set_style_radius(btn, 12, 0);
    lv_obj_add_event_cb(btn, on_toggle, LV_EVENT_CLICKED, NULL);
    s_btn_label = lv_label_create(btn);
    lv_obj_set_style_text_font(s_btn_label, &lv_font_montserrat_14, 0);
    lv_obj_center(s_btn_label);

    update();
}
