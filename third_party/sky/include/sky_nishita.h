/* SPDX-FileCopyrightText: 2020-2025 Blender Authors
 *
 * SPDX-License-Identifier: BSD-3-Clause */

/** \file
 * \ingroup intern_sky_modal
 */

#pragma once

void SKY_single_scattering_precompute_texture(float *pixels,
                                              int stride,
                                              int width,
                                              int height,
                                              float sun_elevation,
                                              float altitude,
                                              float air_density,
                                              float aerosol_density,
                                              float ozone_density);

void SKY_single_scattering_precompute_sun(float sun_elevation,
                                          float angular_diameter,
                                          float altitude,
                                          float air_density,
                                          float aerosol_density,
                                          float r_pixel_bottom[3],
                                          float r_pixel_top[3]);

void SKY_multiple_scattering_precompute_texture(float *pixels,
                                                int stride,
                                                int width,
                                                int height,
                                                float sun_elevation,
                                                float altitude,
                                                float air_density,
                                                float aerosol_density,
                                                float ozone_density);

void SKY_multiple_scattering_precompute_sun(float sun_elevation,
                                            float angular_diameter,
                                            float altitude,
                                            float air_density,
                                            float aerosol_density,
                                            float ozone_density,
                                            float r_pixel_bottom[3],
                                            float r_pixel_top[3]);

/* Distance (km) that white light travels for the transmittance of SKY_multiple_scattering_haze. */
static const float SKY_HAZE_FIT_DISTANCE = 10.0f;
/* Highest altitude (km) of its scattering, above there is no haze to speak of. */
static const float SKY_HAZE_MAX_ALTITUDE = 40.0f;

/* What haze over a finite distance needs, as XYZ like the texture:
 * - white: light of the same strength in all wavelengths,
 * - transmittance: white after SKY_HAZE_FIT_DISTANCE through the air and through the aerosols,
 * - source: light scattered per km at the altitude, by the air from the sun (without the phase
 *   function) and from multiple scattering, by the aerosols from both,
 * - sky: the texture's sky from the horizon (first row) to the zenith, the sine of the elevation is
 *   the square of the row from 0 to 1. Per row towards, beside and opposite to the sun, each as
 *   multiple scattering and the parts for a phase function of one of the air and the aerosols. */
void SKY_multiple_scattering_haze(float sun_elevation,
                                  float altitude,
                                  float air_density,
                                  float aerosol_density,
                                  float ozone_density,
                                  float r_white[3],
                                  float r_transmittance[2][3],
                                  float r_source[4][3],
                                  int num_rows,
                                  float (*r_sky)[3][3][3]);

float SKY_earth_intersection_angle(float altitude);
