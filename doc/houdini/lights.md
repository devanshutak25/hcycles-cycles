# Lights

Cycles renders the standard USD lights that Houdini's Light LOP, Dome Light LOP and Distant Light
LOP create. Their brightness matches Karma within 1%, so a scene lit for Karma looks the same in
Cycles. Emissive geometry (any material with an Emission shader or Principled BSDF emission) is a
light source too.

## Light types

| USD light | Cycles light | Notes |
|---|---|---|
| Sphere light | Point light, or spot light when shaping is used | `radius` in stage units; `treatAsPoint` (or radius 0) gives a point light. A shaping cone (`shaping:cone:angle`, `shaping:cone:softness`) makes it a spot light |
| Rect light | Rectangular area light | `width`, `height`; `texture:file` is mapped over the light |
| Disk light | Round area light | `radius` |
| Distant light | Sun light | `angle` (angular diameter in degrees) |
| Dome light | World background light | `texture:file` as a latitude-longitude environment map |
| Cylinder light | Mesh light | Cycles has no cylinder light: the side of the cylinder (along X, `radius`, `length`) is an emissive tube with the light's radiance, like USD's cylinder light (no light from the caps). Supports color, intensity, exposure, normalize, light linking, the Cycles tab's ray visibility, light group, Multiple Importance and shadow enable and color; no shadow distance, spread, IES or texture settings |

USD portal lights (`PortalLight`) are not supported; use a rect light with the Cycles **Portal**
setting (below) as a portal. Geometry lights (mesh lights) are described
[below](#geometry-lights).

## Instanced lights

Lights that are prototypes of a point instancer (an Instancer LOP whose prototype is a light, or
an Xform holding one) or that are inside native instances render as one light per instance, at
the light's transform times the instance's, like in Karma. The instances share the light's
settings: ray visibility, light group and light linking. Scaled instances of sphere lights and of
normalized lights get a light of their own, so their size and brightness follow the scale.

Limits: instanced lights are not motion blurred, and normalized cylinder lights do not follow a
per-instance scale.

## Geometry lights

Houdini's **Geometry Light** LOP (UsdLux `MeshLightAPI` or `LightAPI` on a mesh, curves or points
prim) makes the geometry itself a light, like an emissive mesh in Blender. Cycles renders it as a
mesh light (*untested*):

- **Material Sync Mode** No Material Response (the default of the Geometry Light LOP), or no bound
  material: the light's Color x Intensity x 2^Exposure (and color temperature) is the emission of
  the surface, replacing its material. **Normalize** divides it by the surface area.
- Material Glow Tints Light (the `MeshLightAPI` default) or Independent: the bound material is
  kept, and its emission lights the scene. The light's Intensity and Color are not applied then
  (exact for the defaults 1 and white).
- Light and shadow linking of the geometry light work like for other lights, and its Cycles tab's
  **Multiple Importance** and **Light Group** apply. A scene with only geometry lights gets no grey
  default world.
- Visibility to camera and other rays is the geometry's own (Render Geometry Settings LOP).

Limits: emission is two-sided; curves and points emit but are not normalized, and Cycles only
finds their light when rays hit them (no light sampling); volumes with `VolumeLightAPI` keep their
own shader. Diffuse and specular multipliers and Karma's light contributions do not apply to
geometry lights; shadow enable and color do (see [Shadows](#shadows)). Normalized instances all
use the area of the first instance.

## Intensity

The delegate converts the USD light attributes so that lights match Karma, both with and without
`normalize`, on meter and centimeter stages:

- The emitted color is `color` x `intensity` x 2^`exposure`.
- **Normalize** (`normalize`) makes the light's power independent of its size, as in USD.
- **Color temperature** (`enableColorTemperature`, `colorTemperature`) multiplies the color with a
  blackbody color.
- **IES profiles** (`shaping:ies:file`) shape the light's emission.
- **Shadows:** `shadow:enable` and `shadow:color`, see [Shadows](#shadows).
- **Visibility:** an invisible light (USD visibility `invisible`) is switched off.

- **Diffuse and specular multipliers:** `diffuse` and `specular` (times those of the light
  filters) scale the light's diffuse and glossy reflection. 0 turns the contribution off, and so
  does a negative value (it is clamped to 0). When both are 0 the light turns off its diffuse
  and glossy rays instead, like the ray visibility settings below. Refraction and volumes are not
  scaled, and neither are caustics through a refractive caster (MNEE or not), whose last event
  before the light is the refraction. Light sampling and bounces both scale each lobe of the
  material, so mixed diffuse and glossy materials converge to the scaled sum, also in the direct
  diffuse and glossy passes. Diffuse includes translucency, sheen and subsurface scattering;
  glossy includes coat, velvet, the reflection side of glass and all of the Chiang and Huang
  hair lobes. Dome lights only take 0 or 1. Cylinder lights only take 0 or 1 for their own
  multipliers (other values are 1, with a warning) and only 1 for those of their light
  filters.

Not read: shadow falloff, IES angle scale and normalization, and most
Karma-specific light attributes (see [Karma light settings](#karma-light-settings)). Use the
Cycles ray visibility settings below for per-ray-type control.

## Shadows

The Light LOP's **Shadow** tab (UsdLux `ShadowAPI`), on every light type, geometry and cylinder
lights included:

- **Enable** (`shadow:enable`, on by default) off: nothing blocks the light. Every light type
  uses a white shadow color for it, which gives exactly the unshadowed light; the shadow rays are
  still traced. Cycles' Cast Shadow off is not used: with Multiple Importance it also loses the
  light that bounce rays bring and is darker.
- **Color** (`shadow:color`, black by default) tints the shadows of the light, a non-physical
  tweak like in Karma: a light that a shadow ray finds blocked with transmission T contributes
  L x (T + (1 - T) x color) instead of L x T. Black is a regular shadow, white no shadow; values
  above 1 brighten the shadow, negative values are 0. Transparent shadows and volumes give T, so
  a half transparent blocker gives a half tinted shadow. The dome light tints the shadows of the
  world; a dome light with a non-black shadow color always samples the world, also a uniform
  color one or with Multiple Importance off (with several dome lights, the first one's shadow
  color applies). The tint follows the light's light linking, shadow linking, light group and light
  passes. A shadow catcher catches the tinted shadow (*untested*).
- Only light sampling (next event estimation) sees the shadow color: a bounce ray that hits the
  light directly is unchanged, and it cannot be "shadowed" because a blocked ray never reaches
  the light. The tinted part therefore has no multiple importance sampling and can be noisier on
  sharp glossy reflections. With direct light sampling set to Forward Path Tracing, or for
  caustics from Shadow Caustics (MNEE), there is no shadow color. Ambient occlusion, bevel and
  the rays that shadow linking sends to a light a bounce ray hit through an excluded blocker are
  not affected.
- A scene without a non-black shadow color renders exactly as before (the kernel feature is off).
- **Distance** (`shadow:distance`, -1 by default: no limit) limits the shadows of the light, like
  in Karma: only blockers within that distance of the shaded point cast shadows, measured in
  world units along the shadow ray (0 is no shadow at all). It works for point, sphere, spot,
  rect, disk and distant lights and the dome light (with several dome lights, the first visible
  one's distance applies to the world). Geometry and cylinder lights are emissive meshes in
  Cycles and do not support it: their shadows are not limited, with a warning in the render
  stats.
- Like the shadow color, the distance applies to light sampling (next event estimation). A
  bounce ray that would have reached the light is still stopped by a blocker beyond the
  distance, so a light sample blocked only beyond the distance contributes the full light
  (without its multiple importance weight): the image converges to the unshadowed light there,
  at the cost of a second shadow ray for those samples only. Only opaque blockers count for this:
  a transparent blocker beyond the distance still dims the bounce ray part of the light a little.
  Volumes are not limited (a volume between the distance and the light still attenuates it).
  Caustics from Shadow Caustics (MNEE), ambient occlusion and shadow linking's rays to a light a
  bounce ray hit are not limited. With a shadow color, blockers within the distance are tinted.
- A scene without a shadow distance renders exactly as before (the kernel feature is off).
- **Falloff** and **Falloff Gamma** (`shadow:falloff`, `shadow:falloffGamma`) are not supported
  (Karma does not list them either): shadows do not fade with distance, with a warning in the
  render stats.

## Cycles light settings

The Light LOP (and the other LOPs that create lights) gets a **Cycles** tab with Blender's light
settings. They are authored as `inputs:cycles:light:<setting>` attributes on the light. Unset
settings use Blender's defaults, except that lights are invisible to camera rays unless you turn
**Camera** on, like in Karma (in Blender lights are visible to the camera).

### Light

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Max Bounces | `inputs:cycles:light:max_bounces` | 1024 | Maximum number of bounces the light contributes to the render |
| Multiple Importance | `inputs:cycles:light:use_mis` | On | Use multiple importance sampling for the light; reduces noise for area lights and sharp glossy materials |
| Shadow Caustics | `inputs:cycles:light:use_caustics` | Off | Generate approximate caustics in shadows of refractive surfaces. The light, the caster and the receiver objects must all have their shadow caustics options on (see [objects.md](objects.md)) |
| Soft Falloff | `inputs:cycles:light:use_soft_falloff` | Off | Sphere lights only: apply falloff to avoid sharp edges where the light's sphere intersects other objects. Off by default so the light is a true sphere like in USD and Karma (in Blender it is on) |
| Spread | `inputs:cycles:light:spread` | 180 | Rect and disk lights only: how widely the light fans out, in degrees (like a gridded softbox). 180 emits over the whole front hemisphere |
| Portal | `inputs:cycles:light:is_portal` | Off | Rect and disk lights only: the light emits nothing itself but guides world (dome light) sampling through windows and openings, to reduce noise in interiors |

Blender's other light settings are the standard USD ones on the Light LOP's other tabs: power is
Intensity/Exposure, Radius/Size are Radius/Width/Height, Spot Size and Blend are Shaping > Cone
Angle and Cone Softness, Cast Shadow is Shadow > Enable (as a white shadow color, see
[Shadows](#shadows)).

### Visibility > Ray Visibility

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Camera | `inputs:cycles:light:visible_camera` | Off (dome: On) | Light visibility for camera rays (the light's shape seen directly by the camera). Unset, Karma's **Render Light Geometry** (`inputs:karma:light:renderlightgeo`) decides. On a dome light it hides the world from the camera, like Blender's World Camera visibility; unset on both, the camera sees the dome |
| Diffuse | `inputs:cycles:light:visible_diffuse` | On | Light contribution to diffuse reflection |
| Glossy | `inputs:cycles:light:visible_glossy` | On | Light contribution to glossy reflection |
| Transmission | `inputs:cycles:light:visible_transmission` | On | Light contribution to transmission |
| Volume Scatter | `inputs:cycles:light:visible_volume_scatter` | On | Light contribution to volume scattering |

### Karma light settings

These Karma light properties (Karma tab of the Light LOP) are used while the Cycles setting is not
authored, like Karma's Render Light Geometry for Camera:

| Karma setting | USD attribute | Cycles setting |
|---|---|---|
| Contributions | `inputs:karma:light:contribs` | Diffuse, Glossy (`reflect` and `coat`), Transmission (`refract`), Volume Scatter ray visibility; `sss` has no Cycles ray type. *Untested* |
| Spread | `inputs:karma:light:spread` | Spread: Karma's 0 (parallel) to 1 (diffuse) as 0 to 180 degrees, linearly (approximate between the ends). *Untested* |

### Light Group

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Light Group | `inputs:cycles:light:lightgroup` | (empty) | Light group the light belongs to. Render it with a light group pass on the Cycles Render Settings LOP, see [aovs.md](aovs.md#light-groups); **Light Group per Light** there gives every light without a group its own |

A dome light's light group also applies to the world background, so the environment lighting ends
up in that group's pass.

### World

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| World Material | `inputs:cycles:light:world_material` | (empty) | Dome lights only: a material used as the Cycles world, like a Blender world. Its surface replaces the dome's color and texture, its volume fills the scene. See [world.md](world.md) |
| Map Resolution | `inputs:cycles:light:map_resolution` | 0 | Dome lights only: resolution of the importance map used to sample the world. 0 is Auto, the resolution of the environment texture (Blender's world Sampling: Auto) |
| Exposure | `inputs:cycles:light:world_exposure` | 0 | Dome lights only: brightens or darkens the world in stops, the dome's own color and texture or its World Material (the strength of its Background shaders), on top of the light's Intensity and Exposure |
| Saturation | `inputs:cycles:light:world_saturation` | 1 | Dome lights only: saturation of the world (0 gray, 2 doubled), the dome's color or the color of the Background shaders of its World Material |
| Rotation | `inputs:cycles:light:world_rotation` | 0 | Dome lights only: turns the world around the light's +Y (its pole) in degrees, counterclockwise seen from above, on top of the light's transform (its texture, or the sky and environment textures of its World Material) |

Exposure, Saturation and Rotation are *untested*.

## Light and shadow linking

Cycles supports USD light linking and shadow linking, set up with Houdini's **Light Linker LOP**
(or by editing the light's `lightLink` and `shadowLink` collections directly), like for Karma:

- **Light linking** limits which objects a light illuminates.
- **Shadow linking** limits which objects cast shadows from a light.

The delegate turns the collections into Cycles light sets and shadow sets, like Blender's light
linking. The results match Karma.

Limits:

- Cycles supports at most 64 light linking sets and 64 shadow linking sets. A set is needed for
  each different combination of links that objects receive, not for each light.
- Native instances (instanceable prims) follow the links of their instance prim, and all points
  of a point instancer follow the links of the point instancer, like USD's light linking. Single
  points, prims inside an instance (instance proxies) and nested instances cannot be linked on
  their own: split the point instancer to link a subset of its points, like for Karma.

## Light filters

Karma's **gobo**, **gel**, **barndoor**, **blocker** and **attenuation** light filters (Light
Filter Library LOP, or the Karma Blocker Light Filter LOP, assigned with the light's Light Filters
parameter, `light:filters`) are supported on all lights except geometry lights
(cylinder lights only take the gel and the constant tint, intensity and exposure), matched against
Karma CPU renders:

- **Gel**: Tint, Intensity, Exposure, Diffuse and Specular as multipliers of the light. Gamma
  raises the light (color times intensity and exposure) to the power and Contrast scales it around
  0.5, both before the tint; Saturation scales the HSV saturation and Brightness is added after it.
  Each is matched alone; combining several of them warns, their order is not verified.
- **Gobo**: the Map projected from the light along its axis, with the light's Cone Angle as the
  half field of view (45 degrees for a cone of 90 or more): image right along the light's +X, up
  along +Y. U/V Scale widen the field of view, U/V Offset move the projection (by the offset over
  the scale; only verified at scale 2). Wrap decal (with the Border color outside), repeat and
  streak; Invert; Effect scales the map. Blur is approximated with cubic interpolation. Tint,
  Intensity, Exposure, Diffuse and Specular as for gels. Behind the light the gobo is black.
- **Barndoor**: Left, Right, Top and Bottom cut the light from that side, in fractions of the
  light's Cone Angle (1 reaches across the cone; a cone of 90 or more spans the half space), each
  Edge adds a soft gradient of that width inward from the door; Invert keeps the cut part. Left
  cuts the light's -X side, Right +X, Top +Y and Bottom -Y. Same math as Houdini's
  `usd_barndoor` (`usd_light.h`), mirrored, on the direction from the sampled point of the light,
  so the cuts of an area light are soft by its size. The light's own barn doors
  (`HoudiniLightBarnDoorAPI`, `barndoorleft` ...) use the same math. Tint, Intensity, Exposure,
  Diffuse and Specular as for gels: the tint colors the whole light. Calibrated on Karma CPU.
- **Blocker**: the light of the surfaces and volumes inside its Shape (a sphere of Radius, a
  capsule along Y of Height and Radius, or a Width x Height x Depth box with a Rounded Corner
  radius, centered in the space of the prim that Space names, else in world space) is
  multiplied by its Tint, Intensity and Exposure; Invert blocks outside the shape instead.
  Falloff softens the edge with a smoothstep of that width centered on the surface. As in Karma,
  the blocker works at the lit point, not along the light's rays: a surface behind it stays lit.
  Unauthored Intensity and Falloff are 0 and 0.1, as the LOP authors them, and a capsule's Height
  is between the centers of its caps. *Not yet matched against Karma*: the rounded corner (here a
  radius). Moving a Space prim other than the filter does not update the light in the viewport.
- **Attenuation**: changes how the light falls off with the distance from the light, with
  Houdini's formulas (`kma_lfilter_attenuation` in `usd_light.h`): Half Distance multiplies the
  light by D^2 x H / (H + D) (half the light at the Distance H), Quadratic Polynomial by D^2 / (a +
  b D + c D^2), Ramp by D^2 x the ramp color between Ramp Near and Ramp Far, None by D^2 (no
  falloff); Decay keeps the physical falloff and fades the light in after Near and out before Far
  (a smoothstep over Near and Far Falloff). D is the distance from the sampled point of the light.
  Unauthored inputs take the shader's defaults (Ramp Near 0, a white to black ramp). On a light
  visible to the camera, its visible surface is scaled with D from the camera (*not checked
  against Karma*). A Quadratic Polynomial that is 0 at D gives black, not infinity.
  Physically Correct (the default) changes nothing, nor does Ramp with Ramp Near not below Ramp
  Far. All ramp interpolations are read as for Karma ramps (Bezier and Hermite as Catmull-Rom).
  *Not yet matched against Karma*. Ignored on dome, distant and cylinder lights.
- A connected Tint or Intensity (for example a noise or ramp of the **Light Projection** VOP,
  `kma_light_projection`) is translated as MaterialX nodes in the light's shader. The projection
  node gives `uv`, `z` (the distance from the light) and `valid`; Orthographic is not supported.

Limits: RenderMan's filters are ignored with a warning, and so are attenuations and
blockers of dome, distant and cylinder lights and the connected inputs of blockers. Gobos and
barndoors of dome, distant and cylinder lights only apply their tint, intensity and exposure, and a Light Projection of a dome or distant light gives uv 0.5, z 1 and valid 1. A gobo
map that is not found (or a UDIM map) gives no gobo. Diffuse and Specular other than 0 or 1 (other
than 1 on cylinder lights) count as 1, and connected inputs of cylinder light filters use their
defaults. A gel can make the light negative (contrast on a dim light): it then subtracts light, as in Karma. Light filter linking is not supported: the filters of a
light apply to all objects. Editing a filter updates its lights in the viewport.

## Dome lights

The dome light's `texture:file` is used as a latitude-longitude environment map, oriented like in
Karma: the top of the image is along the light's +Y axis and the center of the image along its +Z
axis. Rotate the dome light to rotate the environment. The `poleAxis` attribute of newer dome
lights (DomeLight_1 with a Z pole) is not read.

Dome and rect light textures are read in their color space, as in Karma: the `colorSpace` metadata
of `texture:file` when it is authored (`raw` for data), else automatically (8-bit images as sRGB,
float images as scene linear).

Without a texture, the dome light is a uniform color (`color`, `intensity`, `exposure`, color
temperature). A dome light makes the background opaque by default; see Film > Transparent in
[render-settings.md](render-settings.md#notes-on-the-reference).

A scene without any light renders with a uniform grey world (0.5), so that objects are visible;
as soon as the scene has a light, the default world is black.

**Viewport note:** with a dome light in the scene, Houdini's *Display Environment Maps* option
(on by default) draws the dome's texture behind the render. Where the render is transparent, you
see that texture instead of the render's alpha. Turn off Display Environment Maps in the viewport's
display options to check the alpha. With a dome light the viewport image also comes through a
slower path, so the low resolution start of each change is not shown.

## World / environment shaders

See [world.md](world.md).

## Moving and editing lights

Moving, rotating and editing lights updates the viewport render without a restart. Lights are
sampled with Cycles' light tree (Sampling > Lights > Light Tree, on by default), which keeps scenes
with many lights efficient.
