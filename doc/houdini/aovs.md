# AOVs and render passes

Every image Cycles writes besides the beauty is a USD **render var**: a prim under the render
settings that names its source (a Cycles pass, a light path expression, a primvar, ...). The
**Cycles Render Settings LOP** creates these render vars for you from toggles laid out like
Blender's View Layer Passes. You can also author render vars yourself, or render the AOVs of a
Karma Render Settings LOP with Cycles.

All render vars of a render product go into one multi-layer EXR by default, or into one image per
render var with **Split Render Product by Render Var**.

## Passes on the Cycles Render Settings LOP

The **Passes** folder of the Cycles Render Settings LOP has these sections. Each toggle adds one or
more render vars to the render product; the beauty (`color`, RGBA) is always rendered.

### Data

| Toggle | Render var | Cycles pass | Contents |
|---|---|---|---|
| Include > Z | `Depth` | `depth` | Distance from the camera, in stage units |
| Include > Mist | `Mist` | `mist` | Mist factor 0..1, shaped by Passes > Mist Pass in the render settings |
| Include > Position | `Position` | `position` | World position, in stage units |
| Include > Normal | `Normal` | `normal` | World space shading normal |
| Include > Vector | `Vector` | `motion` | Motion vectors in pixels, to the previous and next frame (see [motion-blur.md](motion-blur.md#the-vector-pass)). In the viewport, like Blender's, it is the interactive motion pass: the motion since the previous viewport update, so authored motion and velocities are ignored and a still scene reads 0 |
| Include > UV | `UV` | `uv` | The default UV map |
| Include > Denoising Data | `Denoising Normal`, `Denoising Albedo`, `Denoising Depth` | `denoising_normal`, `denoising_albedo`, `denoising_depth` | The guiding passes used by denoisers, for denoising in compositing |
| Indexes > Object Index | `IndexOB` | `object_id` | The object's **Pass Index** (Render Geometry Settings LOP, see [objects.md](objects.md#relations)), 0 when not set |
| Indexes > Material Index | `IndexMA` | `material_id` | The material's **Pass Index** (`config:cycles:pass_id`, see [materials.md](materials.md)), 0 when not set |
| Debug > Sample Count | `Debug Sample Count` | `sample_count` | Samples taken per pixel as a fraction of the render's samples, 0..1 (useful with adaptive sampling) |
| Debug > Render Time | `Debug Render Time` | `render_time` | Render time per pixel in milliseconds. CPU only, like Blender's |

The Z, Index, Normal, UV and Vector passes only see surfaces whose alpha is at least the
**Alpha Threshold** (render settings, Passes panel, default 0.5).

### Light

These are Blender's light passes, with Blender's EXR names. As in Blender, the Direct and Indirect
passes hold the light without the surface color; multiply them with the Color pass to rebuild the
contribution.

The Volume toggles Scatter, Transmit and Majorant (`VolumeScatter`, `VolumeTransmit`,
`VolumeMajorant`; Cycles passes `volume_scatter`, `volume_transmit`, `volume_majorant`) are
Blender's debug passes of volume rendering (guiding scatter and transmit estimates, the majorant
of null scattering), one float each.

| Row | Direct | Indirect | Color |
|---|---|---|---|
| Diffuse | `DiffDir` (`diffuse_direct`) | `DiffInd` (`diffuse_indirect`) | `DiffCol` (`diffuse_color`) |
| Glossy | `GlossDir` (`glossy_direct`) | `GlossInd` (`glossy_indirect`) | `GlossCol` (`glossy_color`) |
| Transmission | `TransDir` (`transmission_direct`) | `TransInd` (`transmission_indirect`) | `TransCol` (`transmission_color`) |
| Volume | `VolumeDir` (`volume_direct`) | `VolumeInd` (`volume_indirect`) | |

| Other | Render var | Cycles pass | Contents |
|---|---|---|---|
| Emission | `Emit` | `emission` | Light emitted by surfaces seen directly |
| Environment | `Env` | `background` | The world background seen directly |
| Ambient Occlusion | `AO` | `ao` | Ambient occlusion |
| Shadow Catcher | `Shadow Catcher` | `shadow_catcher` | Shadows and reflections on shadow catcher objects (see [objects.md](objects.md)). Like in Blender, without this pass final renders composite the shadows into the beauty (approximate shadow catcher: into its alpha with a transparent background, over the background otherwise); with it the beauty leaves them out. The viewport always composites them. An authored `cycles:film:use_approximate_shadow_catcher` is ignored. A shadow catcher the camera does not see catches nothing: when it is the only one, the Shadow Catcher pass (and `shadow_catcher_matte`) stays 0, where Blender gives the matte the beauty |

### Light Path Expressions

These toggles create render vars with the names and light path expressions of Karma's AOVs, so
comps built for Karma find the images they expect. Cycles has no light path expression engine:
each expression is mapped to the Cycles pass that holds the same light paths. Unlike Blender's
light passes, these include the surface color (albedo), like Karma's.

| Row | Toggle | Render var | Expression |
|---|---|---|---|
| Diffuse | Combined / Direct / Indirect | `combineddiffuse`, `directdiffuse`, `indirectdiffuse` | `C<RD>.*L`, `C<RD>L`, `C<RD>.+L` |
| Glossy Reflection | Combined / Direct / Indirect | `combinedglossyreflection`, `directglossyreflection`, `indirectglossyreflection` | `C<RG>.*L`, `C<RG>L`, `C<RG>.+L` |
| Glossy Reflection | Albedo | `albedoglossyreflection` | `C<RG>A` |
| Glossy Transmission | Combined | `glossytransmission` | `C<TG>.*L` |
| Glossy Transmission | Albedo | `albedoglossytransmission` | `C<TG>A` |
| Volume | Combined / Direct / Indirect | `combinedvolume`, `directvolume`, `indirectvolume` | `CV.*L`, `CVL`, `CV.+L` |
| Other | Direct Emission | `directemission` | `CO` |
| Other | Albedo | `albedo` | `CDA` |

`CO` is Karma's: the emission of objects seen directly, without the lights. Lights the camera sees
(Render Light Geometry on), geometry lights (Geometry Light LOP) and a dome the camera sees are
Karma's `CL` (also `C<L>`; `C<O>` is `CO`), which Cycles renders from its `visible_lights` pass:
`C` = `CL` + `CO`. A transparent film background is in neither. Blender's Emission pass (`Emit`)
still holds the lights the camera sees unless `CO` or `CL` is rendered. A `CO` render var without
`CL` adds an unwritten-to-disk visible lights pass so that `CO` leaves the lights out: one more
3-channel buffer and a write per sample where the camera sees a light.

Cycles writes one buffer per pass type, so a Blender light pass and the expression that uses the
same Cycles pass cannot be rendered together, with and without the albedo. The LOP disables
**Direct** and **Indirect** under Diffuse and Glossy Reflection when the matching Blender pass
(DiffDir, DiffInd, GlossDir, GlossInd) is on. The albedo expressions (`CDA`, `C<RG>A`, `C<TG>A`)
are the Color passes (DiffCol, GlossCol, TransCol) and render together with them.

Expressions other than the ones above (including Karma's shadow and unshadowed expressions) render
black, and a warning is printed.

### Cryptomatte

| Parameter | Default | Description |
|---|---|---|
| Include > Object | Off | Cryptomatte of objects, named after their prim paths |
| Include > Material | Off | Cryptomatte of materials, named after the material prim paths |
| Include > Asset | Off | Cryptomatte of assets: the parent prim path of each object |
| Levels | 6 | Number of objects, materials or assets per pixel that can be separated |

Each render var holds two levels, so the default of 6 levels writes three render vars per layer:
`CryptoObject00`, `CryptoObject01`, `CryptoObject02` (and the same for `CryptoMaterial` and
`CryptoAsset`). This is the standard Cryptomatte layout; compositing tools read all of them
together. Raise Levels when many small objects overlap in a pixel (hair, foliage, motion blur).

The Cryptomatte metadata (layer names, hash type, conversion and the manifest of names) is written
into the EXR header by `husk`, so Nuke's and other Cryptomatte tools can pick objects by name.
Write Cryptomatte to EXR; other formats cannot hold the metadata.

Use the Cryptomatte toggles of the Cycles Render Settings LOP. The Cryptomatte render vars of the
Karma Render Settings LOP use Karma-specific sources and do not produce Cryptomatte with Cycles.

The Cryptomatte, Position, Normal, UV, Vector and denoising normal render vars are authored with
float data types (not color types). This keeps `husk` from converting them from the OpenColorIO
`scene_linear` role to the output color space, which would break the IDs with ACEScg
configurations.

### Shader AOV

The **AOVs** list writes the values of **AOV Output** shader nodes. Add an entry per AOV, with the
same **Name** as the AOV Output node and its **Type** (Color or Value). Materials without that AOV
write black (color) or 0 (value). See [materials.md](materials.md#aov-output-node).

### Primvar AOV

The **Primvars** list writes a primvar of the geometry to an image, without changing any material:
every material and the default shader write it. Give the primvar name (for example `Cd` or a custom
attribute) and its type (Color or Value). Primvar names follow the same rules as in shaders,
including Houdini's names (see [objects.md](objects.md#primvars-in-shaders)). Adding, removing or
changing primvar AOVs updates the render without a restart.

A render var with source type `primvar` (or a source name starting with `primvars:`) does the same
when you author render vars yourself.

### Light Groups

The **Light Groups** list renders one image per light group, with Blender's name
`Combined_<name>`: the light of all lights, emissive objects and the dome light whose
**Light Group** is `<name>`. Set the light group on the Cycles tab of the Light LOP (lights and the
dome light, see [lights.md](lights.md#light-group)) or of the Render Geometry Settings LOP
(emissive objects, see [objects.md](objects.md#shading--light-group)), then add the same name
here. Lights and objects without a light group (or Karma LPE tag, see
[Karma's AOVs](#karmas-aovs)) are in none of these images.

**Light Group per Light** (toggle above the list) sets up a light mix in one click, like V-Ray's
or Corona's LightMix: every light without a Light Group gets its own group named after the light
prim, dome lights go into `Environment`, and every other object without a group (the emissive
ones are the ones that matter) into `Rest`, with a `Combined_<name>` render var for each group.
Lights and objects that already have a group keep it, and lights with a group get its render var.
The groups of all lights then add up to the beauty. Notes:

- Only lights above the Cycles Render Settings LOP in the network are found.
- Lights inside instanceable prims are found; those without a group cannot get one (instance
  proxies cannot be edited) and a warning names them. Their light is in no group.
- Lights with the same name under different parents share one group; a warning names them.
- The warnings show on the node inside the LOP (`aovs`), not on the LOP itself.

Light group images are written noisy unless **Denoise Light Groups** (toggle above the list) is
on: with Denoise on, each light group image is then denoised like the beauty (see
[Denoising and passes](#denoising-and-passes)). Lights and objects without a Light Group use their
Karma LPE tag as their light group (see [Karma's AOVs](#karmas-aovs)).

### Split Render Product by Render Var

With **Split Render Product by Render Var** on, the LOP creates one render product per render var,
named `renderproduct_<AOV>`, and each writes its own image: the Output Picture with `_<AOV>` added
before the extension, for example `shot.0001_DiffDir.exr`. This works like the same option of the
Karma Render Settings LOP.

## Render passes

USD **render pass** prims (`UsdRenderPass`, for example from Houdini's Render Pass LOP) work with
Cycles: render one with `husk --pass <name>` or pick it in the viewport's Render Pass menu. Like
for Karma, the pass's collections choose what renders:

| Pass collection | Effect in Cycles |
|---|---|
| `prune` | The prims are removed from the render |
| `renderVisibility` | Geometry and lights not in it are invisible |
| `cameraVisibility` | Geometry not in it is hidden from the camera (Camera ray visibility off), but still casts shadows and shows in reflections |
| `matte` | Geometry in it is a holdout (zero alpha), like Karma's matte objects |

The pass's `renderSource` gives the render settings, as husk always does. Collections with
`includeRoot`, include and exclude lists or membership expressions work. Checked with `husk --pass`
on OptiX and the CPU; the viewport's Render Pass menu is *untested*.

Limits: geometry inside instanceable prims (native instances) ignores the visibility, camera
visibility and matte collections; it is neither hidden nor matted per instance. Point instancer
prototypes match by their prototype path.

## Authoring render vars yourself

Render vars created with Houdini's Render Var LOP, or written into a USD file, work as long as their
source is one Cycles knows:

| Source name | Source type | Result |
|---|---|---|
| `color`, `depth`, `normal`, `primId`, `instanceId` | `raw` | Hydra's standard AOVs: beauty, depth, normal, and the Hydra prim and instance IDs (Houdini's viewport picks with them). The IDs are written by every shader, so they are not exact on anti-aliased object edges |
| A Cycles pass name, for example `diffuse_direct`, `mist`, `ao`, `shadow_catcher`, `emission`, `background`, `denoising_albedo` | `raw` | That Cycles pass, with a format that fits the pass |
| One of the light path expressions listed above | `lpe` | The Cycles pass with the same light paths, with albedo |
| `CryptoObject00`, `CryptoMaterial01`, ... | `raw` | Cryptomatte ranks (two per render var) |
| `lightgroup:<name>` | `raw` | The light group `<name>` |
| A primvar name, or `primvars:<name>` | `primvar` | Primvar AOV |
| Any other name | `raw` | Shader AOV written by AOV Output nodes of that name |

Data passes should use float data types (`float`, `float3`, `float4`) rather than color types, for
the color conversion reason given under [Cryptomatte](#cryptomatte). When writing with `husk`, set
`driver:parameters:aov:husk:name` on the render var for the layer name; the Cycles Render
Settings LOP does this for you.

## Karma's AOVs

If a **Karma Render Settings LOP** with AOVs is the stage's render settings, Cycles renders as many
of its render vars as it can:

| Karma AOV source | Cycles pass |
|---|---|
| `ray:hitP` | Position |
| `ray:hitPz` | Depth |
| `ray:hitN` | Normal: the Cycles Normal pass, bumped and normal-mapped and flipped toward the camera, unlike Karma's smooth `N` and `ray:hitN_camera` (which can differ on back faces and bumped surfaces) |
| `ray:primid` | Polygon index of meshes, like Karma. The background, and curves and points (Karma: the curve or point index), are -1, also in float images (the Karma LOP's format for it). Karma writes 0 for the background, the same as polygon 0. Pixels on polygon edges and silhouettes hold an average of the IDs, rounded |
| `ray:element` | Polygon index of meshes and instances like `ray:primid`, 0 for curves, points and the background, like Karma |
| `ray:hituv` | Face parameters, like Karma: (s, t) over quads from corner 0 (0, 0) to corner 2 (1, 1), the weights of vertex 1 and 2 on triangles, (0, position along the whole curve) on curves, 0 on points and the background. Exact on parallelogram quads, close on other quads; polygons with more than 4 sides get their own approximate parameters |
| `ray:objectid` | Object index (Hydra's per-gprim `primId`), -1 for the background. Karma's values are its own IDs, so they differ |
| `ray:motionvector` | Motion vectors from the Cycles Vector pass: the screen displacement in pixels (y up, z 0) from shutter open to close of the camera, like Karma. Needs Cycles Motion Blur off (when not set, it is on while the shutter is open: turn off Karma's Enable Motion Blur, `disableMotionBlur`), which renders the image sharp like Karma's Image Blur off; Cycles takes the motion from the previous and next frame, so motion that changes speed within a frame differs from Karma's. Pixels on an edge hold the whole vector of the surface (Karma's hold it times the coverage) |
| `holdouts;shadow;CDL` (Add Holdout Shadows To Beauty) | 1 - Shadow Catcher, clamped at 0: how much of the light the shadow takes from holdout (Background) objects, for each color channel. With the Karma LOP's toggle the beauty alpha keeps the shadows too (Cycles' approximate shadow catcher, at Holdout Shadow Alpha 1). Karma's full shadow is 0.993, not 1. The per-tag form and the other holdout expressions render black |
| `ray:hitdist` | Distance (stage units) from the camera to the hit, also in front of the near clip plane where Cycles starts camera rays. Depth of field (the lens offset) is ignored |
| `ray:direction` | Camera ray direction (world space). Like the other geometry values below, it sums the transparent surfaces the ray passes (length 2 behind one): normalize it if needed |
| `st` | UV |
| `AO` | Ambient occlusion |
| `ray:pixelsamples` (Primary Samples) | Sample count, as Karma's number of samples per pixel |
| The light path expressions listed above, and the beauty `C.*[LO]` | The matching Cycles light pass |
| Per-light beauty `C.*<L.'tag'>` (Beauty > Per LPE Tag) | The light group `tag` (spaces in the tag are kept). Lights and objects without a Cycles Light Group use their Karma LPE tag (`inputs:karma:light:lpetag`, `primvars:karma:object:lpetag`) as their light group; it matters for the ones that emit. A geometry light uses its Karma tag only when the object has no Cycles light group. Render vars of the same group share one image |
| `ray:hitNg`, `ray:hitN_facing`, `ray:hitNg_facing` | Geometric normal; shading or geometric normal flipped toward the camera |
| `ray:hitN_facingratio`, `ray:hitNg_facingratio` | Facing ratio: `abs(dot(N, I))` of the shading or geometric normal |
| `ray:hitP_camera`, `ray:hitN_camera`, `ray:hitNg_camera` | Position (stage units) and normals in camera space, -Z forward like USD cameras. Perspective and orthographic cameras only: with a panoramic camera (Cycles tab of the Camera LOP) the values are rotated |

The geometry values (`Ng`, facing ratios, camera space, `ray:primid`, `ray:element`,
`ray:hituv`, `ray:hitdist`, `ray:direction`) are not Cycles passes: every material and
the default shader compute them with shader nodes and write them to a shader AOV, like the primvar
AOVs. Like other shader AOVs they hold the sum of the surfaces the camera ray passes, up to the
first one whose alpha is at or above the Alpha Threshold: a transparent surface in front adds its
values to the opaque one behind it. The background (world) writes 0, like Karma.

Other Karma AOVs (the shadow and unshadowed expressions, velocity, coat and subsurface tags) have no Cycles pass and render black. Karma's Cryptomatte render vars do not work with Cycles.

When both a Karma and a Cycles Render Settings LOP are in the chain, the Cycles LOP's
**Set as Default Render Settings Prim** makes sure `husk`, ROPs and TOPs use the Cycles settings.

## AOVs in the viewport

Every render var of the viewport's render settings appears in the viewport's **Render Outputs**
menu (the AOV menu of the viewer), so you can look at any pass while you work. Cycles renders the
displayed AOV with every update. To keep the viewport responsive, the AOVs that are not displayed
(depth, IDs and the inputs of slap comps) are refreshed about 0.25 seconds after a change and then
once per second; final renders write all of them completely.

In the viewport the depth AOV is the camera distance in Houdini's linear depth style, like Karma's
(0 for the background): Houdini projects it to draw guides, handles and the grid over the render,
also with a dome light. Files rendered with `husk` keep the camera distance in stage units, with
1e10 for the background.

## Slap comps

- **husk:** put image filter list prims (made with the **Image Filter LOP**) into the **Image
  Filters** parameter of the Cycles Render Settings LOP. `husk` applies them to the rendered AOVs,
  like Karma's slap comps.
- **Copernicus:** the **Slap Comp Import** COP can read the render outputs of the Cycles viewport,
  including the color.

## Denoising and passes

With Denoise on, the beauty is denoised. The other passes are written as rendered; use the
Denoising Data passes to denoise them in compositing if needed.

Light group render vars (`lightgroup:<name>` and Karma's per LPE tag beauty `C.*<L.'tag'>`) and
light pass render vars are denoised too when they ask for it, with the same denoiser
(OpenImageDenoise or OptiX) and the beauty's albedo and normal guides. The light passes are the
diffuse, glossy, transmission and volume passes (direct, indirect and both: `diffuse_direct`,
`glossy_indirect`, `volume`, ...), `emission`, `background` (the environment) and
`visible_lights`, and the Karma LPEs that map to them (`C<RD>L`, `C<RG>.+L`, `C<RD>.*L`, `CVL`,
`CO`, `CL`, ...). They ask for it this way:

- **Cycles:** the **Denoise Light Groups** toggle of the Cycles Render Settings LOP, or a render
  var setting `bool driver:parameters:aov:cycles:denoise = 1` on render vars you author. The
  setting also turns denoising off for a render var (`= 0`) that the Karma list names.
- **Karma:** the light group and light pass render vars named in the **Denoise AOVs** list of the Karma Render
  Settings LOP (the `aovs` of its denoise image filter in `karma:global:imagefilter`), by render
  var name or husk AOV name. With **Separate AOVs for Denoising**, the `<name>_denoise` copy is
  denoised and the original stays noisy.

Each light group and light pass is denoised on its own, so the denoised passes add up to the
denoised beauty closely but not exactly. A light pass without the color (Blender's
`diffuse_direct`, the lighting only) is denoised after the color is divided out. Two render vars of
one light group or light pass, one denoised and one not, get one image each. Light groups and light
passes stay noisy with DLSS or the denoiser upscale. Render vars that ask for denoising but are
neither the beauty, a light group nor a light pass (the data passes: depth, normal, position, UV,
IDs, Cryptomatte, motion vectors, the color passes, AO and shader AOVs) are written noisy, with a
warning in the husk output and the render stats (`cyclesWarnings`). The beauty is always denoised
with Denoise on, also when the Karma list leaves it out.
