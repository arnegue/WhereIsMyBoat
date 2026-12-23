#include "tile_downloader.h"

#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "wifi.h"
#include "lvgl.h"
#include "esp_log.h"
#include "esp_http_client.h"
#include "esp_crt_bundle.h"
#include "esp_timer.h"
#include "pngle.h"
#include "smallBoat.c"

#define TILE_SIZE 256 // Tile size in pixels
#define TILE_PIXELS (TILE_SIZE * TILE_SIZE)

#define TILES_PER_COLUMN 3
#define TILES_PER_ROW 2
#define TILES_COUNT (TILES_PER_COLUMN * TILES_PER_ROW)
#define TILE_CACHE_COUNT (TILES_COUNT * 2)

#define IMAGE_WIDTH (TILES_PER_COLUMN * TILE_SIZE)
#define IMAGE_HEIGHT (TILES_PER_ROW * TILE_SIZE)

#define TILE_URL_TEMPLATE "https://tile.openstreetmap.org/%d/%d/%d.png"
#define TILE_CACHE_TTL_US (7ULL * 24 * 60 * 60 * 1000000)
#define TILE_CACHE_ETAG_SIZE 128
#define TILE_CACHE_LAST_MODIFIED_SIZE 64

static const char *LOG_TAG = "TileDownloader";

typedef struct
{
    int zoom;
    int x;
    int y;
    uint8_t *data;
    size_t data_size;
    uint64_t cached_at_us;
    uint64_t last_used_us;
    uint64_t max_age_us;
    char etag[TILE_CACHE_ETAG_SIZE];
    char last_modified[TILE_CACHE_LAST_MODIFIED_SIZE];
} tile_cache_entry_t; // Structure to hold cached tile information

typedef struct
{
    bool no_store;
    bool no_cache;
    bool max_age_seen;
    uint64_t max_age_us;
    char etag[TILE_CACHE_ETAG_SIZE];
    char last_modified[TILE_CACHE_LAST_MODIFIED_SIZE];
    char date[40];
    char expires[40];
} tile_response_headers_t; // Structure to hold HTTP response headers relevant for caching

typedef struct
{
    esp_http_client_handle_t client;
    tile_response_headers_t response_headers;
    size_t body_size;
    bool body_too_large;
} tile_http_session_t; // Structure to hold HTTP session information for tile downloads

static lv_obj_t *img_widgets[TILES_COUNT] = {NULL};     // Array to hold image widgets
static lv_img_dsc_t img_descs[TILES_COUNT];             // Array to hold image descriptors
static lv_color_t *image_buffers[TILES_COUNT];          // Buffers for image data
static lv_obj_t *shipMarker = NULL;                     // Ship position marked on map
static uint8_t httpData[TILE_PIXELS];                   // Buffer for http
static pngle_t *pngle_handle;                           // PNGLE handle for decoding PNG images
static tile_cache_entry_t tile_cache[TILE_CACHE_COUNT]; // Array to hold cached tile entries

static size_t pixel_index = 0;             // Index to keep track of the current pixel in a tile
static uint8_t tile_index = 0;             // Index to keep track of current tile
static lv_coord_t shipTileCoordinateX = 0; // X-Coordinate of ship in tile
static lv_coord_t shipTileCoordinateY = 0; // Y-Coordinate of ship in tile

// Converts Position to tile coordinates
void position_to_tile_coordinates(double lat, double lon, int zoom, int *x_tile, int *y_tile)
{
    int n = 1 << zoom;
    *x_tile = (int)((lon + 180.0) / 360.0 * n);
    *y_tile = (int)((1.0 - log(tan(lat * M_PI / 180.0) + 1 / cos(lat * M_PI / 180.0)) / M_PI) / 2.0 * n);
}

// Calculates the time-to-live (TTL) for cached tiles in microseconds
bool new_tiles_for_position_needed(const double oldLatitude, const double oldLongitude, const int oldZoom, const double latitude, const double longitude, const int zoom)
{
    int oldX;
    int oldY;
    position_to_tile_coordinates(oldLatitude, oldLongitude, oldZoom, &oldX, &oldY);

    int newX;
    int newY;
    position_to_tile_coordinates(latitude, longitude, zoom, &newX, &newY);

    return (oldX != newX) || (oldY != newY);
}

// Function to calculate pixel coordinates in a tile
void get_pixel_coordinates(const double latitude, const double longitude, const int zoom, lv_coord_t *x_pixel, lv_coord_t *y_pixel)
{
    // Convert latitude and longitude to radians
    double lat_rad = latitude * M_PI / 180.0;

    // Calculate the x and y tile coordinates
    double n = pow(2.0, zoom);
    double x_tile = (longitude + 180.0) / 360.0 * n;
    double y_tile = (1.0 - log(tan(lat_rad) + 1.0 / cos(lat_rad)) / M_PI) / 2.0 * n;

    // Calculate the pixel coordinates within the tile
    *x_pixel = (lv_coord_t)fmod(x_tile * TILE_SIZE, TILE_SIZE);
    *y_pixel = (lv_coord_t)fmod(y_tile * TILE_SIZE, TILE_SIZE);
}

// Adds a shipmarker to screen
void add_ship_marker()
{
    if (shipMarker == NULL)
    {
        shipMarker = lv_img_create(lv_scr_act());
        lv_img_set_src(shipMarker, &smallBoat);
    }

    lv_coord_t xCoord = (TILE_SIZE * 1) + shipTileCoordinateX - (smallBoat.header.w / 2); // Column 0
    lv_coord_t yCoord = (TILE_SIZE * 0) + shipTileCoordinateY - (smallBoat.header.h / 2); // Row 1

    lv_obj_set_pos(shipMarker, xCoord, yCoord);
}

// Updates the ship marker position on the screen based on the given latitude, longitude, and zoom level
void update_ship_marker(const double latitude, const double longitude, const int zoom)
{
    get_pixel_coordinates(latitude, longitude, zoom, &shipTileCoordinateX, &shipTileCoordinateY);
    add_ship_marker();
    lv_obj_invalidate(shipMarker);
}

// Shows all downloaded tiles on screen
void show_tiles()
{
    // Update all tiles at once
    int i = 0;
    for (int row = 0; row < TILES_PER_ROW; row++)
    {
        for (int column = 0; column < TILES_PER_COLUMN; column++)
        {

            if (img_widgets[i] == NULL) // Initial stuff to create image
            {
                // Create an image widget
                img_widgets[i] = lv_img_create(lv_scr_act());

                // Initialize the image descriptor
                img_descs[i].header.always_zero = 0;
                img_descs[i].header.w = TILE_SIZE;
                img_descs[i].header.h = TILE_SIZE;
                img_descs[i].header.cf = LV_IMG_CF_TRUE_COLOR;
                img_descs[i].data_size = TILE_PIXELS * sizeof(lv_color_t);
                img_descs[i].data = (uint8_t *)image_buffers[i];

                // Set the image source to the widget
                lv_img_set_src(img_widgets[i], &img_descs[i]);

                // Position the widget on the screen
                lv_coord_t x = column * TILE_SIZE;
                lv_coord_t y = row * TILE_SIZE;
                lv_obj_set_pos(img_widgets[i], x, y);

                // Move to background so that labels, buttons, etc are in front
                lv_obj_move_background(img_widgets[i]);
            }
            else
            {
                img_descs[i].data = (uint8_t *)image_buffers[i];
            }

            if (column == 1 && row == 0)
            {
                add_ship_marker();
            }

            // Tell screen to updates this on next loading
            lv_obj_invalidate(img_widgets[i]);
            i++;
        }
    }
}

// Gets called every time a pixel of that PNG-data got converted. Converts each pixel int o a lv_color-object and puts it into convertedImageData-buffer
void on_draw(pngle_t *, uint32_t, uint32_t, uint32_t, uint32_t, const uint8_t rgba[4])
{
    uint8_t r = rgba[0]; // 0 - 255
    uint8_t g = rgba[1]; // 0 - 255
    uint8_t b = rgba[2]; // 0 - 255

    image_buffers[tile_index][pixel_index] = lv_color_make(r, g, b); // Convert the RGB values to an lv_color_t and store it in the buffer
    pixel_index = (pixel_index + 1) % TILE_PIXELS;
}

// Copies a header value into a destination buffer, ensuring null termination and avoiding overflow
static void copy_header_value(char *destination, size_t destination_size, const char *value)
{
    if (destination_size > 0)
    {
        snprintf(destination, destination_size, "%s", value);
    }
}

// Parses the Cache-Control header and extracts relevant directives into the headers structure
static void parse_cache_control(const char *value, tile_response_headers_t *headers)
{
    const char *directive = value;
    while (*directive != '\0')
    {
        while (*directive == ',' || *directive == ' ' || *directive == '\t')
        {
            directive++;
        }
        if (*directive == '\0')
        {
            break;
        }

        const char *end = strchr(directive, ',');
        size_t length = end == NULL ? strlen(directive) : (size_t)(end - directive);
        while (length > 0 && (directive[length - 1] == ' ' || directive[length - 1] == '\t'))
        {
            length--;
        }

        if (length == 8 && strncasecmp(directive, "no-store", length) == 0)
        {
            headers->no_store = true;
        }
        else if (length >= 8 && strncasecmp(directive, "no-cache", 8) == 0 &&
                 (length == 8 || directive[8] == '='))
        {
            headers->no_cache = true;
        }
        else if (length > 8 && strncasecmp(directive, "max-age=", 8) == 0)
        {
            char age_value[24];
            size_t age_length = length - 8;
            if (age_length < sizeof(age_value))
            {
                memcpy(age_value, directive + 8, age_length);
                age_value[age_length] = '\0';

                char *parse_end;
                errno = 0;
                unsigned long long seconds = strtoull(age_value, &parse_end, 10);
                if (errno != ERANGE && parse_end != age_value && *parse_end == '\0' &&
                    seconds <= UINT64_MAX / 1000000ULL)
                {
                    headers->max_age_seen = true;
                    headers->max_age_us = (uint64_t)seconds * 1000000ULL;
                }
            }
        }

        if (end == NULL)
        {
            break;
        }
        directive = end + 1;
    }
}

// Handles HTTP events for tile downloads
static esp_err_t tile_http_event_handler(esp_http_client_event_t *event)
{
    if (event->user_data == NULL)
    {
        return ESP_OK;
    }

    tile_http_session_t *session = (tile_http_session_t *)event->user_data;
    if (event->event_id == HTTP_EVENT_ON_HEADER && event->header_key != NULL)
    {
        tile_response_headers_t *headers = &session->response_headers;
        if (strcasecmp(event->header_key, "Cache-Control") == 0 && event->header_value != NULL)
        {
            parse_cache_control(event->header_value, headers);
        }
        else if (strcasecmp(event->header_key, "ETag") == 0 && event->header_value != NULL)
        {
            copy_header_value(headers->etag, sizeof(headers->etag), event->header_value);
        }
        else if (strcasecmp(event->header_key, "Last-Modified") == 0 && event->header_value != NULL)
        {
            copy_header_value(headers->last_modified, sizeof(headers->last_modified), event->header_value);
        }
        else if (strcasecmp(event->header_key, "Date") == 0 && event->header_value != NULL)
        {
            copy_header_value(headers->date, sizeof(headers->date), event->header_value);
        }
        else if (strcasecmp(event->header_key, "Expires") == 0 && event->header_value != NULL)
        {
            copy_header_value(headers->expires, sizeof(headers->expires), event->header_value);
        }
    }
    else if (event->event_id == HTTP_EVENT_ON_DATA && esp_http_client_get_status_code(event->client) == 200)
    {
        if (event->data_len < 0 || (size_t)event->data_len > sizeof(httpData) - session->body_size)
        {
            session->body_too_large = true;
        }
        else if (!session->body_too_large && event->data_len > 0)
        {
            memcpy(httpData + session->body_size, event->data, (size_t)event->data_len);
            session->body_size += (size_t)event->data_len;
        }
    }
    return ESP_OK;
}

// Checks if a given year is a leap year
static bool is_leap_year(const int year)
{
    return year % 4 == 0 && (year % 100 != 0 || year % 400 == 0);
}

// Parses an HTTP date string and converts it to epoch seconds
static bool parse_http_date(const char *date, int64_t *epoch_seconds)
{
    char month_name[4];
    char timezone[4];
    int day;
    int year;
    int hour;
    int minute;
    int second;
    if (sscanf(date, "%*3[^,], %d %3s %d %d:%d:%d %3s",
               &day, month_name, &year, &hour, &minute, &second, timezone) != 7 ||
        strcmp(timezone, "GMT") != 0 || year < 1970 || year > 9999 ||
        day < 1 || day > 31 || hour < 0 || hour > 23 ||
        minute < 0 || minute > 59 || second < 0 || second > 60)
    {
        return false;
    }

    static const char *months[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    int month = 0;
    for (int i = 0; i < 12; i++)
    {
        if (strncasecmp(month_name, months[i], 3) == 0)
        {
            month = i + 1;
            break;
        }
    }
    if (month == 0)
    {
        return false;
    }

    int64_t days = 0;
    for (int current_year = 1970; current_year < year; current_year++)
    {
        days += is_leap_year(current_year) ? 366 : 365;
    }

    static const int days_per_month[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    for (int current_month = 1; current_month < month; current_month++)
    {
        days += days_per_month[current_month - 1];
        if (current_month == 2 && is_leap_year(year))
        {
            days++;
        }
    }
    int max_day = days_per_month[month - 1] + (month == 2 && is_leap_year(year));
    if (day > max_day)
    {
        return false;
    }

    days += day - 1;
    *epoch_seconds = days * 86400 + hour * 3600 + minute * 60 + second;
    return true;
}

// Copies a header value into a destination buffer, ensuring null termination and avoiding overflow
static uint64_t get_cache_max_age_us(const tile_response_headers_t *headers)
{
    if (headers->no_cache)
    {
        return 0;
    }
    if (headers->max_age_seen)
    {
        return headers->max_age_us;
    }

    int64_t date_seconds;
    int64_t expires_seconds;
    if (headers->date[0] != '\0' && headers->expires[0] != '\0' &&
        parse_http_date(headers->date, &date_seconds) &&
        parse_http_date(headers->expires, &expires_seconds))
    {
        if (expires_seconds <= date_seconds)
        {
            return 0;
        }
        return (uint64_t)(expires_seconds - date_seconds) * 1000000ULL;
    }
    return TILE_CACHE_TTL_US;
}

// Finds a cached tile in the cache based on its coordinates
static tile_cache_entry_t *find_cached_tile(const int zoom, const int x, const int y)
{
    for (size_t i = 0; i < TILE_CACHE_COUNT; i++)
    {
        if (tile_cache[i].data != NULL && tile_cache[i].zoom == zoom &&
            tile_cache[i].x == x && tile_cache[i].y == y)
        {
            return &tile_cache[i];
        }
    }
    return NULL;
}

// Removes a cached tile from the cache and frees its memory
static void remove_cached_tile(tile_cache_entry_t *entry)
{
    if (entry->data != NULL)
    {
        heap_caps_free(entry->data);
    }
    memset(entry, 0, sizeof(*entry));
}

// Gets a cache slot for the given tile coordinates, either by finding an empty slot or replacing the least recently used tile
static tile_cache_entry_t *get_cache_slot(const int zoom, const int x, const int y)
{
    tile_cache_entry_t *oldest_entry = &tile_cache[0];
    for (size_t i = 0; i < TILE_CACHE_COUNT; i++)
    {
        tile_cache_entry_t *entry = &tile_cache[i];
        if (entry->data == NULL || (entry->zoom == zoom && entry->x == x && entry->y == y))
        {
            return entry;
        }
        if (entry->last_used_us < oldest_entry->last_used_us)
        {
            oldest_entry = entry;
        }
    }
    return oldest_entry;
}

// Checks if a cached tile is still fresh based on its max age and the current time
static bool is_cached_tile_fresh(const tile_cache_entry_t *entry, const uint64_t now_us)
{
    return entry != NULL && entry->data != NULL && entry->max_age_us > 0 &&
           now_us - entry->cached_at_us < entry->max_age_us;
}

// Stores a downloaded tile in the cache, replacing an existing entry if necessary
static void store_cached_tile(const int zoom, const int x, const int y, const size_t data_size, const tile_response_headers_t *headers, const uint64_t now_us)
{
    if (headers->no_store)
    {
        tile_cache_entry_t *entry = find_cached_tile(zoom, x, y);
        if (entry != NULL)
        {
            remove_cached_tile(entry);
        }
        return;
    }

    uint8_t *data_copy = heap_caps_malloc(data_size, MALLOC_CAP_SPIRAM);
    if (data_copy == NULL)
    {
        ESP_LOGW(LOG_TAG, "RAM cache allocation failed for tile %d/%d/%d", zoom, x, y);
        return;
    }
    memcpy(data_copy, httpData, data_size);

    tile_cache_entry_t *entry = get_cache_slot(zoom, x, y);
    if (entry->data != NULL)
    {
        heap_caps_free(entry->data);
    }
    memset(entry, 0, sizeof(*entry));
    entry->zoom = zoom;
    entry->x = x;
    entry->y = y;
    entry->data = data_copy;
    entry->data_size = data_size;
    entry->cached_at_us = now_us;
    entry->last_used_us = now_us;
    entry->max_age_us = get_cache_max_age_us(headers);
    copy_header_value(entry->etag, sizeof(entry->etag), headers->etag);
    copy_header_value(entry->last_modified, sizeof(entry->last_modified), headers->last_modified);
}

// Downloads a tile and puts it into given buffer
static esp_err_t download_tile(const int x_tile, const int y_tile, const int zoom, size_t *data_size, tile_http_session_t *session)
{
    *data_size = 0;

    uint64_t now_us = (uint64_t)esp_timer_get_time();
    tile_cache_entry_t *cached_tile = find_cached_tile(zoom, x_tile, y_tile);
    if (is_cached_tile_fresh(cached_tile, now_us))
    {
        memcpy(httpData, cached_tile->data, cached_tile->data_size);
        *data_size = cached_tile->data_size;
        cached_tile->last_used_us = now_us;
        ESP_LOGI(LOG_TAG, "Tile cache hit for %d/%d/%d", zoom, x_tile, y_tile);
        return ESP_OK;
    }

    if (wifi_get_state() != CONNECTED)
    {
        ESP_LOGE(LOG_TAG, "Not Downloading. Currently not connected");
        return ESP_FAIL;
    }

    char url[128];
    snprintf(url, sizeof(url), TILE_URL_TEMPLATE, zoom, x_tile, y_tile);

    if (session->client == NULL)
    {
        esp_http_client_config_t config = {
            .url = url,
            .timeout_ms = 5000,
            .crt_bundle_attach = esp_crt_bundle_attach,
            .event_handler = tile_http_event_handler,
            .user_data = session};
        session->client = esp_http_client_init(&config);
        if (session->client == NULL)
        {
            ESP_LOGE(LOG_TAG, "Failed to initialize HTTP client for %s", url);
            return ESP_FAIL;
        }
    }
    else
    {
        esp_err_t err = esp_http_client_set_url(session->client, url);
        if (err != ESP_OK)
        {
            ESP_LOGE(LOG_TAG, "Failed to set tile URL %s: %s", url, esp_err_to_name(err));
            return err;
        }
    }

    esp_err_t err = esp_http_client_set_header(session->client, "User-Agent", "WhereIsMyBoat/1.0 (+https://github.com/arnegue/WhereIsMyBoat; contact: arne-@hotmail.de)");
    if (err == ESP_OK)
    {
        err = esp_http_client_delete_header(session->client, "If-None-Match");
        if (err == ESP_ERR_NOT_FOUND)
        {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK)
    {
        err = esp_http_client_delete_header(session->client, "If-Modified-Since");
        if (err == ESP_ERR_NOT_FOUND)
        {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK && cached_tile != NULL && cached_tile->etag[0] != '\0')
    {
        err = esp_http_client_set_header(session->client, "If-None-Match", cached_tile->etag);
    }
    if (err == ESP_OK && cached_tile != NULL && cached_tile->last_modified[0] != '\0')
    {
        err = esp_http_client_set_header(session->client, "If-Modified-Since", cached_tile->last_modified);
    }
    if (err != ESP_OK)
    {
        ESP_LOGE(LOG_TAG, "Failed to set request headers for %s: %s", url, esp_err_to_name(err));
        return err;
    }

    memset(&session->response_headers, 0, sizeof(session->response_headers));
    session->body_size = 0;
    session->body_too_large = false;
    err = esp_http_client_perform(session->client);
    if (err != ESP_OK)
    {
        ESP_LOGE(LOG_TAG, "Tile request failed for %s: %s", url, esp_err_to_name(err));
        esp_http_client_close(session->client);
        return err;
    }

    esp_err_t result = ESP_FAIL;
    int64_t content_length = esp_http_client_get_content_length(session->client);
    int status_code = esp_http_client_get_status_code(session->client);
    if (status_code == 304 && cached_tile != NULL && cached_tile->data != NULL)
    {
        memcpy(httpData, cached_tile->data, cached_tile->data_size);
        *data_size = cached_tile->data_size;
        uint64_t response_time_us = (uint64_t)esp_timer_get_time();
        cached_tile->cached_at_us = response_time_us;
        cached_tile->last_used_us = response_time_us;
        if (session->response_headers.no_cache)
        {
            cached_tile->max_age_us = 0;
        }
        else if (session->response_headers.max_age_seen ||
                 (session->response_headers.date[0] != '\0' && session->response_headers.expires[0] != '\0'))
        {
            cached_tile->max_age_us = get_cache_max_age_us(&session->response_headers);
        }
        if (session->response_headers.etag[0] != '\0')
        {
            copy_header_value(cached_tile->etag, sizeof(cached_tile->etag), session->response_headers.etag);
        }
        if (session->response_headers.last_modified[0] != '\0')
        {
            copy_header_value(cached_tile->last_modified, sizeof(cached_tile->last_modified), session->response_headers.last_modified);
        }
        if (session->response_headers.no_store)
        {
            remove_cached_tile(cached_tile);
        }
        result = ESP_OK;
        ESP_LOGI(LOG_TAG, "Tile not modified; using cached %d/%d/%d", zoom, x_tile, y_tile);
    }
    else if (status_code != 200)
    {
        ESP_LOGE(LOG_TAG, "Tile request failed (%s): HTTP %d", url, status_code);
    }
    else if (session->body_too_large || content_length <= 0 ||
             (uint64_t)content_length > sizeof(httpData) ||
             session->body_size != (size_t)content_length)
    {
        ESP_LOGE(LOG_TAG, "Invalid tile response size for %s: received %u of %lld bytes",
                 url, (unsigned)session->body_size, (long long)content_length);
    }
    else
    {
        *data_size = session->body_size;
        result = ESP_OK;
        uint64_t response_time_us = (uint64_t)esp_timer_get_time();
        store_cached_tile(zoom, x_tile, y_tile, session->body_size, &session->response_headers, response_time_us);
    }

    if (result == ESP_OK)
    {
        ESP_LOGI(LOG_TAG, "Downloaded %u bytes from %s", (unsigned)*data_size, url);
    }
    return result;
}

// Sets up the tile downloader, initializes PNGLE and allocates buffers for tiles
esp_err_t setup_tile_downloader()
{
    // instantiate PNGLE and set callbacks
    pngle_handle = pngle_new();
    pngle_set_draw_callback(pngle_handle, on_draw);

    // instantiate buffers
    for (int i = 0; i < TILES_COUNT; i++)
    {
        image_buffers[i] = (lv_color_t *)heap_caps_malloc(TILE_PIXELS * sizeof(lv_color_t), MALLOC_CAP_SPIRAM); // Buffer for one tile
        if (image_buffers[i] == NULL)
        {
            ESP_LOGE(LOG_TAG, "Failed to allocate memory for tile in PSRAM");
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

// Downloads and displays tiles for given position and zoom level
esp_err_t download_and_display_image(const double latitude, const double longitude, const int zoom)
{
    esp_err_t ret = ESP_OK;
    // Get tile coordinates
    int baseX;
    int baseY;
    position_to_tile_coordinates(latitude, longitude, zoom, &baseX, &baseY);

    // Get coordinates to put ship marker on tile
    get_pixel_coordinates(latitude, longitude, zoom, &shipTileCoordinateX, &shipTileCoordinateY);

    tile_http_session_t http_session = {0};

    // Download and draw tiles
    for (int row = 0; row < TILES_PER_ROW; row++)
    {
        for (int column = 0; column < TILES_PER_COLUMN; column++)
        {
            int xTile = baseX + column - 1; // -1 so that the current position is in the middle
            int yTile = baseY + row;
            size_t tile_data_size;

            if (download_tile(xTile, yTile, zoom, &tile_data_size, &http_session) == ESP_OK)
            {
                int fed = pngle_feed(pngle_handle, httpData, tile_data_size);
                if (fed < 0 || (size_t)fed != tile_data_size)
                {
                    ESP_LOGE(LOG_TAG, "PNG decode failed for tile %d/%d: %s (consumed %d of %u bytes)",
                             zoom, xTile, pngle_error(pngle_handle), fed, (unsigned)tile_data_size);
                    ret = ESP_FAIL;
                }
                pngle_reset(pngle_handle);
            }
            else
            {
                ESP_LOGE(LOG_TAG, "Problem when download tile %d/%d at %d/%d", xTile, yTile, column, row);
                ret = ESP_FAIL;
            }

            tile_index = (tile_index + 1) % TILES_COUNT;
            lv_timer_handler();
        }
    }

    if (http_session.client != NULL)
    {
        esp_http_client_cleanup(http_session.client);
    }

    show_tiles();
    return ret;
}
