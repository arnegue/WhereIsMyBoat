#ifndef OPENWATERS_H_
#define OPENWATERS_H_

#include <stdbool.h>
#include "global.h"

enum Validity
{
    NO_CONNECTION,
    CONNECTION_BUT_NO_DATA,
    CONNECTION_BUT_CORRUPT_DATA,
    VALID
};

// Received vessel data via OpenWaters
struct AIS_DATA
{
    double longitude;       // Current longitude
    double latitude;        // Current latitude
    char time_utc[64];      // Timepoint of last AIS data
    int mmsi;               // MMSI of ship
    char shipName[128];     // Name of ship
    enum Validity validity; // Validity of this struct
};

// Setup for web socket task
void setup_openwaters(const char mmsi[MMSI_LENGTH]);

// Sets new MMSI
void set_mmsi(const char mmsi[MMSI_LENGTH]);

// Returns last AIS-Data struct
struct AIS_DATA *get_last_ais_data();

#endif // OPENWATERS_H_
