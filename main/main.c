#include <math.h>
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lvgl.h"

#include "display.h"
#include "global.h"
#include "wifi.h"
#include "wifi_ui.h"
#include "nvs_wrapper.h"
#include "mmsi_setup_ui.h"
#include "openwaters.h"
#include "tile_downloader.h"

// Tag for ESP-log functions
static const char *LOG_TAG = "main";

#define MAX_ZOOM_LEVEL 19                                 // Actually it's 20, but then we have a problem that it won't fit in 2*3 tiles
#define MIN_ZOOM_LEVEL 0                                  // Minimum
#define TILE_DOWNLOAD_RETRY_DELAY_US (10LL * 1000 * 1000) // Retry after x seconds if any tile download fails
uint8_t currentZoom = 10;                                 // Current zoom Level (needs to be stored outside for zoom button callbacks)

// Gets called if zoom in button event occurred. Increases zoom
void zoom_in_button_callback(lv_event_t *)
{
    if (currentZoom <= MAX_ZOOM_LEVEL)
    {
        currentZoom++;
    }
    ESP_LOGI(LOG_TAG, "zoom_in_button_callback! Zoom: %d", currentZoom);
}

// Gets called if zoom out button event occurred. Decreases zoom
void zoom_out_button_callback(lv_event_t *)
{
    if (currentZoom > MIN_ZOOM_LEVEL)
    {
        currentZoom--;
    }
    ESP_LOGI(LOG_TAG, "zoom_out_button_callback! Zoom: %d", currentZoom);
}

// Puts decimal position to a degree position string with N/S or E/W char infront
void decimal_to_dms(const double decimal, char *result, const bool isLat)
{
    char direction;
    int degrees;
    int minutes;
    double seconds;

    if (isLat)
    {
        direction = (decimal >= 0) ? 'N' : 'S';
    }
    else
    {
        direction = (decimal >= 0) ? 'E' : 'W';
    }

    double abs_decimal = fabs(decimal);
    degrees = (int)abs_decimal;
    double fractional_part = abs_decimal - degrees;
    minutes = (int)(fractional_part * 60);
    seconds = (fractional_part * 60 - minutes) * 60;
    sprintf(result, "%c %d°%02d'%02.0f", direction, degrees, minutes, seconds);
}

// Helper to create a button with an icon, position and event callback
lv_obj_t *create_button(lv_obj_t *parent, const void *icon, const lv_coord_t x_pos, const lv_coord_t y_pos, lv_event_cb_t event_cb)
{
    // Create a button on the screen
    lv_obj_t *btn = lv_btn_create(parent);

    // Set button position and size
    lv_obj_set_pos(btn, x_pos, y_pos);
    lv_obj_set_size(btn, 50, 50); // width = 50, height = 50

    // Add an event callback to the button
    lv_obj_add_event_cb(btn, event_cb, LV_EVENT_CLICKED, NULL);

    // Add a label to the button
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, icon);
    lv_obj_center(label); // Center the label within the button
    return btn;
}

// Create state marker (colored dot)
lv_obj_t *setup_state_marker()
{
    lv_obj_t *stateMarker = lv_obj_create(lv_scr_act());
    lv_obj_set_size(stateMarker, 25, 25);                      // Dot size
    lv_obj_set_style_radius(stateMarker, LV_RADIUS_CIRCLE, 0); // Make it circular
    lv_obj_set_style_bg_opa(stateMarker, LV_OPA_COVER, 0);     // Fully opaque
    lv_obj_set_pos(stateMarker, 765, 10);
    return stateMarker;
}

// Updates the state marker depending on the validity
void update_state_marker(lv_obj_t *stateMarker, const enum WIFI_STATE wifiState, const enum Validity validity)
{
    if (wifiState != CONNECTED)
    {
        lv_obj_set_style_bg_color(stateMarker, lv_color_hex(0x000000), 0); // Black color
    }
    else
    {
        switch (validity)
        {
        case NO_CONNECTION:
            lv_obj_set_style_bg_color(stateMarker, lv_color_hex(0xFF0000), 0); // Red color
            break;
        case CONNECTION_BUT_NO_DATA:
            lv_obj_set_style_bg_color(stateMarker, lv_color_hex(0xFFA500), 0); // Orange color
            break;
        case CONNECTION_BUT_CORRUPT_DATA:
            lv_obj_set_style_bg_color(stateMarker, lv_color_hex(0xFFFF00), 0); // Yellow color
            break;
        case VALID:
            lv_obj_set_style_bg_color(stateMarker, lv_color_hex(0x00FF00), 0); // Green color
            break;
        default:
            lv_obj_set_style_bg_color(stateMarker, lv_color_hex(0xFFFFFF), 0); // Black color
            break;
        }
    }
}

// Creates a white text-label which will hold the ship's name, position and last timepoint
lv_obj_t *setup_boat_info_box()
{
    // Create white container
    lv_coord_t containerXSize = 225;
    lv_coord_t containerYSize = 120;
    lv_coord_t containerXPos = 0;
    lv_coord_t containerYPos = LCD_V_RES - containerYSize;

    lv_obj_t *boat_info_box = lv_obj_create(lv_scr_act());
    lv_obj_set_scroll_dir(boat_info_box, LV_DIR_HOR); // Allow horizontal scrolling only
    lv_obj_set_size(boat_info_box, containerXSize, containerYSize);
    lv_obj_set_pos(boat_info_box, containerXPos, containerYPos);

    // Create label
    lv_obj_t *label = lv_label_create(boat_info_box);
    lv_label_set_text(label, "Waiting for data...");
    return label;
}

// Sets up a copyright box at the bottom right of the screen
void setup_copyright_box()
{
    // Create white container
    lv_coord_t containerXSize = 400;
    lv_coord_t containerYSize = 50;
    lv_coord_t containerYPos = LCD_V_RES - containerYSize;
    lv_coord_t containerXPos = LCD_H_RES - containerXSize;

    lv_obj_t *copyright_box = lv_obj_create(lv_scr_act());
    lv_obj_set_scroll_dir(copyright_box, LV_DIR_HOR); // Allow horizontal scrolling only
    lv_obj_set_size(copyright_box, containerXSize, containerYSize);
    lv_obj_set_pos(copyright_box, containerXPos, containerYPos);

    // Create label
    lv_obj_t *label = lv_label_create(copyright_box);
    lv_obj_align(label, LV_ALIGN_TOP_LEFT, 0, -10);
    lv_obj_set_style_text_font(label, &lv_font_montserrat_12, 0);
    lv_label_set_text(label, "Map data from (C) OpenStreetMap\nAIS data from Open Water Software, LLC");
}

// Puts ship's name, position and last timepoint into given text label
void update_text_label(lv_obj_t *label, const struct AIS_DATA *aisData)
{
    char labelBuffer[192];
    char latitudeBuffer[20];
    char longitudeBuffer[20];

    decimal_to_dms(aisData->latitude, latitudeBuffer, true);
    decimal_to_dms(aisData->longitude, longitudeBuffer, false);

    char timeBuffer[9]; // HH:MM:SS is 8 characters + 1 for null terminator
    if (strlen(aisData->time_utc) >= 19)
    {
        memcpy(timeBuffer, aisData->time_utc + 11, 8);
        timeBuffer[8] = '\0';
    }
    else
    {
        timeBuffer[0] = '\0';
    }

    snprintf(labelBuffer, sizeof(labelBuffer), "%s\n%s\n%s\n%s %s", aisData->shipName, latitudeBuffer, longitudeBuffer, timeBuffer, "UTC");
    lv_label_set_text(label, labelBuffer);
}

// Creates a black sidebar with setup and zoom buttons
void create_sidebar_with_buttons()
{
    // Create a sidebar container
    lv_obj_t *sidebar = lv_obj_create(lv_scr_act());
    uint8_t sideBarWidth = 100;
    lv_obj_set_size(sidebar, sideBarWidth, lv_pct(100)); // 100 pixels wide, full height
    lv_obj_set_style_bg_color(sidebar, lv_color_black(), 0);
    lv_obj_align(sidebar, LV_ALIGN_RIGHT_MID, 0, 0); // Align to the right side

    // Add buttons to the sidebar
    uint8_t btnXPos = 5;
    create_button(sidebar, LV_SYMBOL_WIFI, btnXPos, 50, wifi_setup_button_callback);
    create_button(sidebar, LV_SYMBOL_GPS, btnXPos, 120, mmsi_setup_button_callback);

    lv_obj_t *divider = lv_obj_create(sidebar);
    lv_obj_set_size(divider, lv_pct(75), 2);
    lv_obj_set_style_bg_color(divider, lv_color_hex(0x888888), 0);
    lv_obj_set_pos(divider, btnXPos + 2, 200);

    // Zoom Buttons
    create_button(sidebar, LV_SYMBOL_PLUS, btnXPos, 232, zoom_in_button_callback);
    create_button(sidebar, LV_SYMBOL_MINUS, btnXPos, 286, zoom_out_button_callback);
}

// Downloads tiles while showing a loading spinner
esp_err_t download_tiles(const double latitude, const double longitude, const int zoom)
{
    // Create a spinner
    lv_obj_t *spinner = lv_spinner_create(lv_scr_act(), 10000, 200);
    lv_obj_set_size(spinner, 100, 100);
    lv_obj_center(spinner);

    // Download tiles
    esp_err_t error = download_and_display_image(latitude, longitude, zoom);

    // Delete spinner
    lv_obj_del(spinner);
    return error;
}

void app_main(void)
{
    ESP_LOGI(LOG_TAG, "Starting up");

    // Set some default helper values for previous position and zoom level
    double prevLatitude = 0;
    double prevLongitude = 0;
    uint8_t prevZoom = currentZoom;

    // Wifi setup
    wifi_init();
    wifi_connect_last_saved(false);

    // Display setup
    init_display();

    // Tile downloader setup
    setup_tile_downloader();

    // Open Waters setup with last stored MMSI or default if none stored
    char mmsi[MMSI_LENGTH];
    if (get_last_stored_mmsi(mmsi) != ESP_OK)
    {
        strcpy(mmsi, "245242000");
        store_mmsi(mmsi);
    }
    ESP_LOGI(LOG_TAG, "Loaded MMSI: %s", mmsi);
    setup_openwaters(mmsi);

    // Add small widgets
    setup_copyright_box();
    create_sidebar_with_buttons();
    lv_obj_t *stateMarker = setup_state_marker();
    lv_obj_t *boat_info_box = setup_boat_info_box();
    update_display();

    // Try to load last positions
    if (get_last_stored_position(&prevLatitude, &prevLongitude) != ESP_OK)
    {
        // Set default to Wedel/SH/Germany
        prevLatitude = 53.5743;
        prevLongitude = 9.6826;
    }
    ESP_LOGI(LOG_TAG, "Loaded last position: %f / %f", prevLatitude, prevLongitude);

    bool initialDownload = false;
    int64_t nextTileDownloadRetryUs = 0;

    esp_err_t downloadRet = ESP_OK;
    while (1)
    {
        enum WIFI_STATE wifiState = wifi_get_state();
        enum Validity aisValidity = NO_CONNECTION;
        if (wifiState == CONNECTED)
        {
            const struct AIS_DATA *aisData = get_last_ais_data();

            // If data is valid and a new map has to be downloaded
            if (aisData->validity == VALID)
            {
                bool positionChanged = (!AreEqual(prevLatitude, aisData->latitude)) || (!AreEqual(prevLongitude, aisData->longitude));

                // If position changed, update NVS
                if (positionChanged)
                {
                    store_position(aisData->latitude, aisData->longitude);
                }

                if (new_tiles_for_position_needed(prevLatitude, prevLongitude, prevZoom, aisData->latitude, aisData->longitude, currentZoom) &&
                    esp_timer_get_time() >= nextTileDownloadRetryUs)
                {
                    ESP_LOGI(LOG_TAG, "New position, updating map with new tiles...");
                    downloadRet = download_tiles(aisData->latitude, aisData->longitude, currentZoom);
                    if (downloadRet != ESP_OK)
                    {
                        nextTileDownloadRetryUs = esp_timer_get_time() + TILE_DOWNLOAD_RETRY_DELAY_US;
                        ESP_LOGW(LOG_TAG, "Map download failed; retrying in %d seconds", (int)(TILE_DOWNLOAD_RETRY_DELAY_US / 1000000));
                    }
                    else
                    {
                        nextTileDownloadRetryUs = 0;
                    }
                }
                // Position changed (zoom didn't) but not enough for new tiles to download
                else if (positionChanged)
                {
                    ESP_LOGI(LOG_TAG, "New position, only updating marker...");
                    update_ship_marker(aisData->latitude, aisData->longitude, currentZoom);
                }
                else
                {
                    // AIS Data are valid but nothing (position or zoom) changed
                }

                update_text_label(boat_info_box, aisData);

                if (downloadRet == ESP_OK)
                {
                    prevZoom = currentZoom;
                    prevLatitude = aisData->latitude;
                    prevLongitude = aisData->longitude;
                }
            }
            // Invalid data, but: zoom changed or there was no initial download yet
            else if (((prevZoom != currentZoom) || (!initialDownload)) &&
                     esp_timer_get_time() >= nextTileDownloadRetryUs)
            {
                esp_err_t initialDownloadRet = download_tiles(prevLatitude, prevLongitude, currentZoom);
                if (initialDownloadRet == ESP_OK)
                {
                    initialDownload = true;
                    prevZoom = currentZoom;
                    nextTileDownloadRetryUs = 0;
                }
                else
                {
                    nextTileDownloadRetryUs = esp_timer_get_time() + TILE_DOWNLOAD_RETRY_DELAY_US;
                    ESP_LOGW(LOG_TAG, "Initial map download failed; retrying in 30 seconds");
                }
            }
            aisValidity = aisData->validity;
        }
        update_state_marker(stateMarker, wifiState, aisValidity);

        update_display();

        vTaskDelay(100 / portTICK_PERIOD_MS); // Adjust for the actual delay if necessary
    }
}
