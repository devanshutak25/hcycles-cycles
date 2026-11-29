# Cameras

Cycles renders USD cameras: perspective and orthographic projection, focal length, apertures and
their offsets, clipping range, depth of field (F-Stop and Focus Distance), the shutter for motion
blur and exposure. Blender's extra camera settings are on the **Cycles** tab of the Camera LOP.

## USD camera settings

| Camera LOP parameter | USD attribute | Cycles |
|---|---|---|
| Projection | `projection` | Perspective or orthographic camera (replaced by a Panorama Type, below) |
| Focal Length, Horizontal/Vertical Aperture and Offset | `focalLength`, `horizontalAperture`, ... | Field of view and view window, conformed to the image like Karma |
| Clipping Range | `clippingRange` | Near and far clipping |
| F-Stop, Focus Distance | `fStop`, `focusDistance` | Depth of field: aperture size = focal length / (2 F-Stop). F-Stop 0 turns it off, and so does the render setting `disableDepthOfField` (or Karma's `karma:global:enable_dof` off) for every camera (*untested*) |
| Focal Length, F-Stop, Focus Distance, animated | `focalLength`, `fStop`, `focusDistance` time samples | With motion blur on, sampled over the shutter at the motion steps of the camera transform (so a shutter that is not centred on the frame keeps its timing). An animated focal length gives zoom blur, and zoom vectors in the Vector pass, like Blender's animated lens (perspective cameras only). An animated F-Stop or Focus Distance blurs the depth of field, for example a focus pull. Apertures, their offsets, the clipping range and panorama settings are taken at the frame (*untested*) |
| Shutter Open, Shutter Close | `shutter:open`, `shutter:close` | Motion blur shutter, see [motion-blur.md](motion-blur.md) |
| Exposure (and Exposure Time, ISO, F-Stop, Responsivity) | `exposure`, `exposure:time`, `exposure:iso`, `exposure:fStop`, `exposure:responsivity` | Image brightness: 2^exposure x time x ISO / 100 / fStop^2 x responsivity, multiplied with the film Exposure render setting, like Karma |

## Cycles settings

The Camera LOP's **Cycles** tab authors `primvars:cycles:camera:<setting>` primvars on the camera
(the tables below leave out the `primvars:` prefix). Changing them updates a running render. Settings
that are not authored use the defaults below (Blender's). Angles are in degrees. `cycles:camera:*`
attributes without the prefix (from earlier builds) are still read, but do not update a running
render.

### Lens

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Panorama Type | `cycles:camera:panorama_type` | None | Render a panoramic image with this projection instead of the camera's perspective or orthographic projection: Equirectangular (`equirectangular`), Equiangular Cubemap Face (`equiangular_cubemap_face`), Mirror Ball (`mirrorball`), Fisheye Equidistant (`fisheye_equidistant`), Fisheye Equisolid (`fisheye_equisolid`), Fisheye Lens Polynomial (`fisheye_lens_polynomial`), Central Cylindrical (`panorama_central_cylindrical`) |
| Field of View | `cycles:camera:fisheye_fov` | 180 | Fisheye types: field of view of the lens |
| Fisheye Lens | `cycles:camera:fisheye_lens` | 10.5 | Fisheye Equisolid: focal length of the lens, in the unit of the aperture (millimeters) |
| Latitude Min, Max | `cycles:camera:latitude_min`, `latitude_max` | -90, 90 | Equirectangular: vertical range of the panorama |
| Longitude Min, Max | `cycles:camera:longitude_min`, `longitude_max` | -180, 180 | Equirectangular: horizontal range of the panorama |
| K0 .. K4 | `cycles:camera:fisheye_polynomial_k0` .. `k4` | Blender's | Fisheye Lens Polynomial: coefficients of the lens polynomial (from a lens calibration) |
| Min, Max Longitude | `cycles:camera:central_cylindrical_range_u_min`, `_u_max` | -180, 180 | Central Cylindrical: horizontal range |
| Min, Max Height | `cycles:camera:central_cylindrical_range_v_min`, `_v_max` | -1, 1 | Central Cylindrical: vertical range |
| Custom Lens Script | `cycles:camera:custom_script` | (empty) | OSL camera shader (`.osl` or `.oso` file) that generates the camera rays, like Blender's Custom camera type. It replaces the projection and the panorama type. CPU and OptiX only |

**Custom lenses:** the script's parameters come from `primvars:cycles:camera:script:<parameter>`
primvars on the camera (add them with an Edit Properties or Attribute Wrangle LOP, for example a
float `primvars:cycles:camera:script:distortion`); unset parameters use the script's defaults.
Parameters of type float, int (or bool), float vectors and colors, and string work. Editing them
updates a running render. See Blender's manual for writing OSL camera shaders. Besides
`position`, `direction` and `throughput`, a script can output `vector clip_range`: the near and
far distance along each ray from its position, replacing the camera's clipping range for that ray
(for example to look through a wall). Leave it at (0, 0, 0) to use the clipping range. *Untested.*

**Karma lens shaders:** a camera with Karma's Use Lens Shader on (Camera LOP, Karma tab) renders
through a shipped OSL camera, unless it has a Cycles custom lens or panorama. CPU and OptiX only:
other devices render the camera's projection with a warning.
- Karma Physical Lens (`kma_physicallens`, as Lens Material or Lens Shader VOP): OpenCV distortion,
  curvature, tilt, shift, tint, exposure and vignetting (`hdcycles_physical_lens.osl`).
- Karma Room Lens (`kma_roomlens`, as Lens Material or Lens Shader VOP, `hdcycles_room_lens.osl`): the packed room map
  that Karma Room Map reads, in Bake Box mode (the 5 walls of the box in a 3 x 3 grid, seen from
  the camera with each ray starting at the box) and Bake Slice mode (4 depth ranges in the corner
  tiles), with each ray clipped like Karma's (the clip range output above). Matches Karma CPU
  tile by tile.
- Karma UV Lens (`kma_uvlens`) renders a UV unwrap, which an OSL camera cannot: bake with the
  Karma Texture Baker settings or the Bake render settings instead (a warning says so).

Panoramic cameras look down the camera's -Z axis like any USD camera; an equirectangular camera
sees all around it (render it at a 2:1 resolution). The fisheye types use the camera's aperture as
the sensor size, so a 36 x 24 aperture behaves like Blender's default sensor. Houdini's own camera
overlay (frustum, guides) still draws the perspective projection.

### Depth of Field > Aperture

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Blades | `cycles:camera:blades` | 0 | Number of blades in the aperture for polygonal bokeh (at least 3, 0 for a round bokeh). The aperture size comes from the camera's F-Stop |
| Rotation | `cycles:camera:blades_rotation` | 0 | Rotation of the blades |
| Ratio | `cycles:camera:aperture_ratio` | 1 | Distortion to simulate an anamorphic lens bokeh |

### Motion Blur

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Shutter Curve | `cycles:camera:shutter_curve` | Constant | Weight of the motion blur samples over the shutter, from Shutter Open (left) to Shutter Close (right), like Blender's Shutter Curve. A Houdini float ramp. *Untested* |

The ramp is sampled like Karma's ramps (see Materials): Constant and Linear keys are exact,
Monotone Cubic and B-Spline keys are approximations and the other spline bases are Catmull-Rom.
A camera without a curve uses Cycles' constant shutter.

### Motion Blur > Rolling Shutter

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Rolling Shutter | `cycles:camera:rolling_shutter_type` | None | Type of rolling shutter effect matching CMOS-based cameras, with motion blur: None (`none`) or Top-Bottom (`top`) |
| Rolling Shutter Duration | `cycles:camera:rolling_shutter_duration` | 0.1 | Scanline "exposure" time for the rolling shutter effect: 0 scans the image over the whole shutter, 1 exposes all scanlines over the whole shutter |

### Stereoscopy

Blender's Spherical Stereo, for VR panoramas: each pixel's ray starts from an eye turned around
the middle of the eyes. Render the left and the right eye in two renders (two cameras or two
Edit Properties of the eye). Only Panorama Types: Cycles offsets perspective rays around world +Z,
which is not up in Y-up stages, and custom (OSL) lens rays around their view axis, so perspective
cameras and custom lenses ignore the eye (an OSL camera can offset its rays itself). Perspective stereo is two cameras, like Blender's non-spherical stereo (Houdini's stereo
camera rigs). Karma has no stereo camera settings to map. *Untested*

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Spherical Stereo Eye | `cycles:camera:stereo_eye` | None | Eye to render: None (`none`), Left (`left`) or Right (`right`) |
| Interocular Distance | `cycles:camera:interocular_distance` | 0.065 | Distance between the eyes, in scene units |
| Mode | `cycles:camera:convergence_mode` | Off-Axis | Off-Axis (`offaxis`) and Toe-in (`toe`) turn the eyes towards the convergence plane (the same for spherical stereo), Parallel (`parallel`) keeps them parallel |
| Convergence Plane Distance | `cycles:camera:convergence_distance` | 1.95 | Distance of zero parallax, in scene units |
| Use Pole Merge | `cycles:camera:use_pole_merge` | Off | Fade the eye distance to 0 towards the camera's up and down poles |
| Pole Merge Start Angle, End Angle | `cycles:camera:pole_merge_angle_from`, `cycles:camera:pole_merge_angle_to` | 60, 75 | Angles above or below the horizon where the fade starts and where the eye distance is 0, in degrees |

Blender also offsets the noise pattern of each eye (seed per view): both eyes here use the same
seed unless their Seed render settings differ.

## Limits

- Changing a Cycles camera setting while the viewport renders does not update the render yet:
  restart the render (viewport display options, or toggle the renderer) to see it.
- Perspective stereo is not exposed (only Spherical Stereo, above). The dicing camera is a render setting
  (Subdivision > Dicing Camera, see [render-settings.md](render-settings.md)).
- Lens distortion and split diopter (USD 26 camera schemas) are ignored.
- In the free viewport camera (not looking through a camera prim) the Cycles settings and the
  exposure do not apply.
