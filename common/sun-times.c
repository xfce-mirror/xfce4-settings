/*
 *  Copyright (c) 2026 Grigory Tuboltsev <gtubolcev@gmail.com>
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU Library General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License along
 *  with this program; if not, write to the Free Software Foundation, Inc.,
 *  51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.
 */

/*
 * Sunrise and sunset for the rules of the theme schedule.
 *
 * The times are computed by libgweather, without network access, for the
 * location stored as /Xfce/ThemeSchedule/Latitude and Longitude.
 */

#include "sun-times.h"
#include "theme-utils.h"

#ifdef HAVE_LIBGWEATHER
#include <libgweather/gweather.h>
#endif



/* whether @time_str is the time of a rule at sunrise or sunset, not a time
 * of the day like "21:00" */
gboolean
sun_times_is_sun_time (const gchar *time_str)
{
    return g_strcmp0 (time_str, "sunrise") == 0 || g_strcmp0 (time_str, "sunset") == 0;
}



/* whether this build computes sunrise and sunset */
gboolean
sun_times_can_compute (void)
{
#ifdef HAVE_LIBGWEATHER
    return TRUE;
#else
    return FALSE;
#endif
}



/* FALSE if no location was set or it is invalid */
gboolean
sun_times_get_location (XfconfChannel *channel,
                        gdouble *latitude,
                        gdouble *longitude)
{
    if (!xfconf_channel_has_property (channel, THEME_SCHEDULE_LATITUDE_PROP)
        || !xfconf_channel_has_property (channel, THEME_SCHEDULE_LONGITUDE_PROP))
        return FALSE;

    *latitude = xfconf_channel_get_double (channel, THEME_SCHEDULE_LATITUDE_PROP, 0.0);
    *longitude = xfconf_channel_get_double (channel, THEME_SCHEDULE_LONGITUDE_PROP, 0.0);

    return *latitude >= -90.0 && *latitude <= 90.0 && *longitude >= -180.0 && *longitude <= 180.0;
}



/* -1 if the sun does not rise or set today (polar day or night) */
static gint
sun_times_get_minutes_since_midnight (gdouble latitude,
                                      gdouble longitude,
                                      gboolean sunrise)
{
    gint minutes_since_midnight = -1;
#ifdef HAVE_LIBGWEATHER
    GSettingsSchemaSource *source = g_settings_schema_source_get_default ();
    GSettingsSchema *schema;
    GWeatherLocation *location;
    GWeatherInfo *info;
    time_t unix_time;

    /* libgweather aborts without its settings schema */
    schema = source != NULL ? g_settings_schema_source_lookup (source, "org.gnome.GWeather4", TRUE) : NULL;
    if (schema == NULL)
    {
        g_warning_once ("The settings schema org.gnome.GWeather4 is not installed, rules at sunrise and sunset are skipped");
        return -1;
    }
    g_settings_schema_unref (schema);

    /* NULL without the libgweather database of places */
    location = gweather_location_new_detached ("", NULL, latitude, longitude);
    if (location == NULL)
    {
        g_warning_once ("libgweather has no database of locations, rules at sunrise and sunset are skipped");
        return -1;
    }

    info = gweather_info_new (location);
    if (sunrise ? gweather_info_get_value_sunrise (info, &unix_time)
                : gweather_info_get_value_sunset (info, &unix_time))
    {
        /* only the time of day counts, so a sunset just after midnight, as
         * in Reykjavik in June, gives 00:05 */
        GDateTime *at = g_date_time_new_from_unix_local (unix_time);

        minutes_since_midnight = g_date_time_get_hour (at) * 60 + g_date_time_get_minute (at);
        g_date_time_unref (at);
    }

    g_object_unref (info);
    g_object_unref (location);
#endif

    return minutes_since_midnight;
}



/* the time of a rule today in minutes since midnight; -1 if @time_str is
 * invalid or the rule has no time today, e.g. without a location */
gint
sun_times_get_rule_time (const gchar *time_str,
                         XfconfChannel *channel)
{
    gdouble latitude, longitude;

    if (!sun_times_is_sun_time (time_str))
        return theme_utils_parse_schedule_time (time_str);

    if (!sun_times_get_location (channel, &latitude, &longitude))
        return -1;

    return sun_times_get_minutes_since_midnight (latitude, longitude, g_strcmp0 (time_str, "sunrise") == 0);
}
