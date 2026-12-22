#pragma once

#include <stdbool.h>

#define CF_CORNERS_DEFAULT_ENABLED    true
#define CF_CORNERS_DEFAULT_RADIUS     14.0
#define CF_CORNERS_DEFAULT_CONTINUOUS true
#define CF_CORNERS_MIN_RADIUS         0.0
#define CF_CORNERS_MAX_RADIUS         40.0

typedef struct {
    bool enabled;
    double radius;      /* Logical pixels (Cutefish native window radius is 14) */
    bool continuous;    /* true = cubic superellipse squircle, false = circular arc */
} CfCornersConfig;

void cf_config_init_defaults(CfCornersConfig *cfg);
void cf_config_clamp(CfCornersConfig *cfg);
int  cf_config_path(char *buf, unsigned long size);
int  cf_socket_path(char *buf, unsigned long size);
bool cf_config_load(CfCornersConfig *cfg);
bool cf_config_save(const CfCornersConfig *cfg);
