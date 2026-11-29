# Materials

Cycles renders three kinds of materials in Houdini:

1. **Cycles materials**, built from the Cycles shader nodes inside a **USD Cycles Material
   Builder**. This gives you every Cycles feature and matches Blender.
2. **Karma and MaterialX materials** (Karma Material Builder, MaterialX Standard Surface, OpenPBR,
   ...), which the delegate translates to Cycles nodes.
3. **UsdPreviewSurface** materials, also translated.

When a material has several networks, Cycles uses its own network (render context `cycles`) first,
then the MaterialX networks (render contexts `mtlx` and `kma`), then the universal network
(UsdPreviewSurface). So a material can carry a Cycles version next to its Karma version, and each
renderer picks its own.

## USD Cycles Material Builder

To create a Cycles material:

1. In a **Material Library LOP** (or another material network), press Tab and choose
   **Cycles > USD Cycles Material Builder**.
2. Dive inside. The Tab menu has a **Cycles** sub-menu with all Cycles shader nodes. The builder
   also accepts Houdini's USD Preview nodes.
3. Connect your shader (for example a **Cycles Principled BSDF**) to the surface input of the
   builder's output node, and a displacement network (for example **Cycles Displacement**) to its
   displacement input.

Volume shaders (Principled Volume, Volume Scatter, ...) can be connected to the surface input as
well: Houdini's builder authors every Cycles shader as the surface terminal, and the delegate sends
a volume shader to the Volume input of the Cycles material.

The builder is a regular Houdini material builder. Its parameters can be promoted, and the nodes
inside can be wired like any VOP network. When Houdini writes the material to USD, it uses the
Cycles shader translator that comes with the plugin, which converts ramps and angles (see
[Ramps, curves and angles](#ramps-curves-and-angles)).

### The Settings tab

Builders made with the shelf tool have a **Settings** tab like Blender's Material Properties >
Settings panel. The settings are authored as `config:cycles:<setting>` attributes on the material
prim, and only when they differ from their default. Unset settings use the Cycles defaults, which
are Blender's. Materials that are not Cycles networks (MaterialX, Karma, UsdPreviewSurface) use
Displacement and Bump for their displacement output, so it displaces the surface like in Karma.

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Pass Index | `config:cycles:pass_id` | 0 | Index number for the Material Index render pass (render var with source name `material_id`) |
| Volume Stack Priority | `config:cycles:volume_stack_priority` | 0 | Nested dielectrics (see below). 0 disables it |
| Surface > Displacement | `config:cycles:displacement_method` | Bump Only | How the displacement output is used: Bump Only (`bump`), Displacement Only (`true`, true displacement of the surface) or Displacement and Bump (`both`, true displacement with bump mapping for the finer details) |
| Surface > Emission Sampling | `config:cycles:emission_sampling_method` | Auto | Sampling strategy for emissive surfaces: None, Auto, Front, Back, Front and Back |
| Surface > Transparent Shadows | `config:cycles:use_transparent_shadow` | On | Use transparent shadows for this material if it contains a Transparent BSDF. Turning it off renders faster but shadows are not accurate |
| Surface > Bump Map Correction | `config:cycles:use_bump_map_correction` | On | Apply corrections to solve shadow terminator artifacts caused by bump mapping |
| Volume > Sampling | `config:cycles:volume_sampling_method` | Multiple Importance | Sampling method for volumes: Distance, Equiangular, Multiple Importance |
| Volume > Interpolation | `config:cycles:volume_interpolation_method` | Linear | Interpolation of smoke and fire volumes: Linear or Cubic |
| Volume > Step Rate | `config:cycles:volume_step_rate` | 1 | Scale of the distance between volume shader samples. Lower values give more accurate and detailed results, but take longer |

Builders created with older versions have no Settings tab: right-click the builder (or several
selected builders) and choose **Add Cycles Material Settings**.

### Nested dielectrics

Water in a glass with ice cubes is modeled with overlapping surfaces: the water surface goes a
little into the glass wall, and the ice cubes go a little out of the water. Give the materials a
**Volume Stack Priority**, higher for the medium that wins where they overlap, for example glass
3, ice 2, water 1. Inside a medium of higher priority, the Glass, Refraction and Principled BSDFs
(and the MaterialX and OSL dielectric closures) of a lower priority material are skipped like a
Transparent BSDF. The others refract with the IOR relative to the medium on the other side
(water to glass: 1.5 / 1.33), so there is no dark ring of total internal reflection at the
interfaces. Media of the same priority nest: inside a medium of its own priority a surface refracts
against that medium, so overlapping objects of one material merge. With a scene default priority
(Karma priorities, see below) they do not nest: overlapping objects of equal priority refract at
each of their surfaces, as in Karma. Like Blender's proposed Volume Stack Priority (PR #118478). Limits: the camera must
start outside the media, at most 3 nested media are tracked, volume absorption of a masked
medium still applies where media overlap, and shadow rays ignore priorities. Nested dielectrics
are *untested*.

Karma's **Dielectric Priority** also works, per object (`primvars:karma:object:dielectricpriority`,
Karma tab of the Render Geometry Settings LOP) and per material (`inputs:karma:dielectricpriority`,
Karma Material Properties). In Karma 0 is the highest priority and the default, so while any prim
has a Karma priority, the dielectrics without one take priority 0, as in Karma: for glass (unset),
ice 1 and water 2, the glass wins. The render setting `cycles:integrator:dielectric_default_priority`
(Cycles numbers, 0 none) sets this scene default instead. Karma priority `k` is Cycles priority
`1000 - k`. An object priority overrides the material's, as in Karma (geometry properties beat
Karma Material Properties): `primvars:cycles:object:dielectric_priority` in Cycles numbers (higher
wins, 0 turns it off for the object), else the Karma one. A surface with only an object or the
default priority enters its medium only when it has a dielectric closure (an IOR other than 1) and
the path did not pass through its transparency: cutout cards (alpha), fog and volume boundaries
never mask the media they are in. A surface that entered its medium always leaves it at a back face. Limits: an open
surface (card, plane) with an object priority that is entered through a mask, for example a cutout
leaf with a priority from a Render Geometry Settings LOP on `/*` inside water, never leaves its
medium and masks the lower priority dielectrics after it on the path; give such cards no priority.
Any synced material with a Karma priority turns the scene default on, also when nothing is bound
to it, so equal priorities no longer nest in the whole scene. *Untested.* Not read: the global
Dielectric Priority of the Karma render settings, and Karma priorities on point instances.

True displacement subdivides nothing by itself: Cycles displaces the vertices the mesh has. Turn
on **Adaptive Subdivision** for the object (Render Geometry Settings LOP, Cycles tab) so Cycles
dices the mesh finely enough, also for polygon meshes (see [objects.md](objects.md#subdivision)).

## The shader nodes

Every user-facing Cycles shader node is a VOP node named **Cycles <Blender name>** (node type
`cycles_<cycles name>`). The nodes are laid out like Blender 5.3's shader nodes: the same parameter
order, labels, menus, collapsible panels, rules for hiding inputs and default values. Parameter
names are the Cycles socket names, so USD files are portable between Houdini and other Cycles
hosts. Every node's inputs, defaults, ranges and menu choices are listed in
[nodes.md](nodes.md), and F1 on a node shows the same list in Houdini's help browser.

The Tab menu groups the nodes like Blender's Add menu:

| Tab menu | Nodes |
|---|---|
| Cycles > Input | Ambient Occlusion, Attribute, Bevel, Camera Data, Color Attribute, Curves Info, Dome Texture (world materials, see [world.md](world.md)), Fresnel, Geometry, Layer Weight, Light Path, Object Info, Particle Info, Point Info, Raycast, Scene Time, Tangent, Texture Coordinate, UV Map, Volume Info, Wireframe |
| Cycles > Input > Constant | Color, Value |
| Cycles > Output | AOV Output |
| Cycles > Shader | Add Shader, Background, Diffuse BSDF, Emission, Glass BSDF, Glossy BSDF, Hair BSDF, Holdout, Metallic BSDF, Mix Closure Weight, Mix Shader, Principled BSDF, Principled Hair BSDF, Principled Volume, Ray Portal BSDF, Refraction BSDF, Sheen BSDF, Subsurface Scattering, Toon BSDF, Translucent BSDF, Transparent BSDF, Volume Absorption, Volume Coefficients, Volume Scatter |
| Cycles > Displacement | Bump, Displacement, Normal Map, Vector Displacement |
| Cycles > Color | Blackbody, Brightness/Contrast, Color Ramp, Combine Color, Gamma, Hue/Saturation/Value, Invert Color, Light Falloff, Mix (color), Mix (Legacy), RGB Curves, RGB to BW, Separate Color, Wavelength |
| Cycles > Texture | Brick, Checker, Environment, Gabor, Gradient, IES, Image, Magic, Noise, Sky, Voronoi, Wave and White Noise Texture |
| Cycles > Utilities > Math | Boolean Math, Clamp, Float Curve, Integer Math, Map Range (float), Math, Mix (float) |
| Cycles > Utilities > Vector | Combine XYZ, Get Vector Component, Map Range (vector), Mapping, Mix (vector, uniform and non-uniform factor), Normal, Parallax Occlusion, Radial Tiling, Separate XYZ, Set Normal, Vector Curves, Vector Math, Vector Rotate, Vector Transform |
| Cycles > Script | Script (OSL), see [osl.md](osl.md) |

Blender's Mix and Map Range nodes switch their data type with a menu. In Cycles each data type is
a separate node, so the Tab menu has several nodes labelled **Cycles Mix** (one for colors under
Color, one for floats under Utilities > Math, two for vectors under Utilities > Vector: with a
single factor and with a per-component factor) and two labelled **Cycles Map Range** (float and
vector). The node type names tell them apart: `cycles_mix_color`, `cycles_mix_float`,
`cycles_mix_vector`, `cycles_mix_vector_non_uniform`, `cycles_map_range`, `cycles_vector_map_range`.
**Mix (Legacy)** (`cycles_mix`) is the old color mix node.

The **Background** shader is meant for world shaders, see [world.md](world.md).

### Defaults

Houdini only writes parameters that differ from the node's default value. The delegate applies the
same defaults as the UI (Blender's defaults, which sometimes differ from the raw Cycles defaults),
so an untouched parameter renders the value you see in the parameter editor.

### Ramps, curves and angles

- **Color Ramp**, **Float Curve**, **RGB Curves** and **Vector Curves** use Houdini ramp
  parameters. When the material is written to USD, the Cycles shader translator bakes each ramp to
  the 256-entry lookup table Cycles uses, with each key's own interpolation. Houdini's monotone
  cubic keys approximate Blender's curve handles, so curves can differ slightly from the same curve
  drawn in Blender. RGB Curves apply the combined curve (C) first and then the R, G and B curves,
  like Blender. Vector Curves map -1..1 to -1..1, like Blender. A Color Ramp whose keys are all
  Constant becomes a constant interpolation ramp.
- **Angles are in degrees**, like in Blender: Mapping and texture mapping rotation, Vector Rotate,
  Sky Texture, Gabor Texture, hair offsets and others. The translator writes radians to USD, so USD
  files keep Cycles units. Hip files saved before angles were shown in degrees are converted once
  when they are loaded; animated angles in such files stay in radians and need to be fixed by hand.
- Ramps and degrees rely on the shader translator in the plugin's `husdplugins` folder. If it is
  missing (for example when an incomplete install is on the Houdini path), ramps fall back to
  Houdini's own ramp export, which loses per-key interpolation.

### Textures

The **Image Texture** and **Environment Texture** nodes read any image format OpenImageIO reads,
and Houdini's `.rat` files (also UDIM tiles, MaterialX/Karma images and dome/rect light textures):
those are converted once with Houdini's image library to TIFF files with the same data type in
`%TEMP%\hdCycles_houdini_images` (again when the `.rat` file changes), which Cycles reads like any
other file. Delete that folder to free the space.

- **Color space:** leave it on automatic to let Cycles detect it: 8-bit images are read as sRGB,
  float images as scene linear. Use a raw or non-color space for data textures (roughness, normal
  maps, masks). This also works with ACES OpenColorIO configurations.
- **UDIMs:** file names with `<UDIM>` (`1001`, `1002`, ...) or `<UVTILE>` (`u1_v1`, `u2_v1`, ...)
  read all tiles found next to the file.
- **Missing files** render with the node's missing color.
- **Copernicus and COP images** (`op:` paths, in the Houdini session): converted with Houdini's
  image library into the same cache folder as `.rat` files, and converted again only when the COP
  cooks a different image. When the COP network changes (or the frame changes, for a time
  dependent COP), Houdini tells the render and the images update without a material edit, like
  with Karma (*untested* in the viewport). **Reload Textures** converts them again too.
- **Texture cache and size limit:** see [rendering.md](rendering.md#texture-cache).
- **Changed files:** a texture file that changes on disk is reloaded the next time the material is
  edited. To reload without editing anything, use **Reload Textures** in the viewport's renderer
  menu.

### Raycast node

The **Raycast** node casts a ray and reads the hit point. Its **Attributes** panel has four slots:
type an attribute name into a slot, and the slot's color, factor and alpha outputs return that
attribute at the hit point (like the attribute outputs Blender adds to its Raycast node). Objects
can be hidden from Raycast rays with the **Raycast** toggle of their ray visibility (see
[objects.md](objects.md)).

### Parallax Occlusion node

The **Parallax Occlusion** node (Cycles > Utilities > Vector, not in Blender) returns the texture
coordinates where the view ray hits a height map below the surface, for bricks, tiles or cobbles
that look deep without displacement. Connect the height map (1 = the surface, 0 = the deepest
point) into **Height** and the node's **Vector** output into the Vector input of the color, normal
and roughness textures. **Depth** is the depth of the height field in UV units, **Steps** the
number of layers searched (1 to 64, more is slower but avoids stepping at grazing angles), **UV Map** the
UV map of the tangent frame (empty: the default UV map, like the Normal Map node).

The delegate expands the node into standard nodes: Steps + 1 copies of the nodes linked to Height,
each reading the texture coordinates of one layer. In those copies, the inputs that read UVs
(unlinked texture Vector inputs, links from a Texture Coordinate or UV Map UV output, or from the
same output as the node's own Vector input) read the shifted coordinates; procedural textures on
Generated or Object coordinates are not shifted. The silhouette of the mesh does not change. The
Parallax Occlusion node is *untested*.

### Geometry node: Pointiness and Random Per Island

The **Geometry** node's **Pointiness** (convex edges bright, concave dark, for edge wear and dirt
masks) and **Random Per Island** (a random value per connected part of a mesh) work on meshes like
in Blender. They are computed only when a shader uses them, and again when the points move or the
topology changes. Subdivision meshes get them on the control mesh, interpolated by the
subdivision, like Blender. Pointiness matches Blender's on the same mesh; Random Per Island has the
same islands as Blender, but different values per island.

### AOV Output node

The **AOV Output** node writes a value to a shader AOV, which you render with a render var of the
same name (Passes > Shader AOV on the Cycles Render Settings LOP, see [aovs.md](aovs.md)). In
Houdini it is a pass-through node: connect your shader into its **shader** input and its output
into the material output. Houdini only exports nodes connected to the output, and the delegate
skips the pass-through when it builds the Cycles shader. You can chain several AOV Output nodes.

### Reading attributes (primvars)

The **Attribute**, **UV Map**, **Color Attribute**, **Normal Map** and **Tangent** nodes read USD
primvars by name, including Houdini's names (`Cd`, `uv`, `Alpha`, ...) and per-instance primvars of
instancers. See [objects.md](objects.md#primvars-in-shaders).

## UsdPreviewSurface

UsdPreviewSurface materials are translated to a Principled BSDF, UsdUVTexture to an Image Texture
node and UsdPrimvarReader to an Attribute node. The results match Karma within a few percent.

| UsdPreviewSurface input | Cycles translation |
|---|---|
| `diffuseColor` | Base Color (USD's default 0.18) |
| `emissiveColor` | Emission Color, strength 1 |
| `metallic`, `roughness`, `ior` | Metallic, Roughness, IOR (metallic workflow) |
| `useSpecularWorkflow`, `specularColor` | Specular workflow: specularColor is the reflectance at normal incidence (F0) and becomes the Specular Tint; metallic and ior are not used |
| `clearcoat`, `clearcoatRoughness` | Coat Weight, Coat Roughness (USD's default 0.01) |
| `opacity`, `opacityThreshold` | Alpha; an opacityThreshold above 0 makes a cutout. `opacityMode` is not used: opacity is always presence (no refraction for `transparent`). In MaterialX materials the threshold and the specular workflow are applied the same way (untested) |
| `normal` | Tangent space normal, through a Normal Map node |
| `displacement` | Displacement node in object space: Height = displacement, Midlevel 0, Scale 1. How it is used follows the material's Displacement setting (Bump Only by default) |
| `occlusion` | Not translated |

| UsdUVTexture / UsdPrimvarReader | Cycles translation |
|---|---|
| `file`, `st`, `wrapS`/`wrapT` | Image file, texture coordinate, extension (`repeat` = periodic) |
| `sourceColorSpace` | `raw` reads data, `sRGB`, `auto` and `unknown` use automatic detection. USD's standard names (`srgb_rec709_scene`, `lin_rec709_scene`, ...) use the OpenColorIO space of that name; without it `srgb_rec709_scene` is Cycles' sRGB and `lin_rec709_scene` is scene linear (warned when scene linear is not Rec.709), other names are read as scene linear |
| `scale`, `bias` | Applied to the outputs (for example to unpack normal maps), only when authored as values; connected scale or bias inputs are ignored |
| `fallback` | Color for missing files and UDIM tiles (black by default, like Karma), and for geometry without the primvar of a primvar reader |
| `rgb`, `a` | Color with associated alpha, and the file's alpha, as in Karma (see [Image alpha](#image-alpha)) |
| `r`, `g`, `b` | The channels of the color (with associated alpha, after scale and bias), through a Separate Color node. A single channel texture repeats its value in all three, a two channel texture its first channel, like the UsdUVTexture spec |
| `UsdTransform2d` | Mapping node (Point): `in` times `scale`, rotated counterclockwise by `rotation` degrees, both about the UV origin (0, 0), plus `translation` (untested). Connected `rotation`, `scale` and `translation` are ignored with a warning: their authored values are used |

### Image alpha

UsdUVTexture and the MaterialX image nodes (`image`, `tiledimage`, the hex tiled images) return the
color with associated (premultiplied) alpha, as Karma does, whether the alpha output is used or not.
The alpha output is the file's alpha.

- Files with straight alpha (PNG, TGA, straight TIFF) are premultiplied per texel in linear space
  when the image is loaded: the color space conversion first, then times alpha, before any filtering
  or mipmaps, so hard alpha edges (cutouts) have no colored fringe. 8- and 16-bit files with straight
  alpha are then stored as half float (twice the memory of an 8-bit RGBA image).
- Files with associated alpha (EXR, associated TIFF, Houdini's `.rat` and `op:` images) are converted
  as stored, without unpremultiplying first, as Karma does for `.rat` and sRGB-tagged EXR files. So an
  8-bit `.rat` (premultiplied in its sRGB encoding) reads darker at alpha < 1 than with Cycles'
  Automatic alpha.

These nodes use the Cycles alpha type `auto_scene_linear`. The Cycles Image Texture node of Cycles
shader networks and the light textures (rect light, dome) keep Blender's Automatic alpha, where 8-bit
files are premultiplied in their sRGB encoding and the color is unpremultiplied when the Alpha output
is connected. A file that is read by both kinds is loaded twice, once per alpha type.

Not like Karma: data images (MaterialX `vector`/`float` outputs, or the `raw` color space) with
straight alpha are read unpremultiplied; Karma premultiplies 8-bit ones in their sRGB encoding.

## MaterialX and Karma materials

Materials made with the Karma Material Builder or MaterialX nodes are translated when the scene is
rendered. Houdini's USD libraries build a MaterialX document per material, and the delegate turns
it into a Cycles shader graph.

**Supported:**

- Surface shaders: `standard_surface`, `open_pbr_surface`, `UsdPreviewSurface`, `gltf_pbr` and the
  Disney shaders (`disney_principled`, `disney_brdf_2012`, `disney_bsdf_2015`; untested), all mapped
  to the Principled BSDF. The `standard_surface` and `open_pbr_surface` `transmission_color` tints
  every interface, as their graphs and Karma do, so a closed object transmits it squared; a thin-walled
  surface tints it once per crossing. The Principled BSDF has one base color, so a partly transmissive
  surface mixes the squared color into it by the transmission weight.
- About 100 nodes of the MaterialX standard and PBR libraries: images (`image`, with UDIM file
  names; colors have associated alpha like Karma's, see [Image alpha](#image-alpha)), math (add, multiply, mix, clamp, power, dot, cross product, normalize, transforms,
  comparisons, ...), noise (`noise2d/3d`, `fractal2d/3d`, `cellnoise2d/3d`, `worleynoise2d/3d`), `flake2d/3d`,
  color (luminance, HSV conversion, premultiply, blackbody), compositing (blend modes, `over`,
  `in`, `out`, `mask`, `matte`, `disjointover`), geometry (`texcoord`,
  `geompropvalue`, `geomcolor`, position, normal, tangent, bitangent, `time`), normal maps and
  height to normal, and closures (`dielectric_bsdf`, `conductor_bsdf`, `generalized_schlick_bsdf`,
  `subsurface_bsdf`, `sheen_bsdf`, `burley_diffuse_bsdf`, `translucent_bsdf`, `uniform_edf`,
  `conical_edf`, `measured_edf`, `generalized_schlick_edf` (untested), `multiply` of an EDF by a
  color (keeps the color), `surface`, `surface_unlit`, `displacement`), `artistic_ior` (reflectivity and edge color to the
  complex IOR, used by the artistic Fresnel mode of Lama Conductor and Lama Dielectric; untested),
  hair (`chiang_hair_bsdf` as the Principled Hair BSDF
  with the Chiang model, `chiang_hair_roughness`, `chiang_hair_absorption_from_color`,
  `deon_hair_absorption_from_melanin`), and volumes (`volumematerial`, `volume`,
  `anisotropic_vdf` and `absorption_vdf` as Cycles' Volume Coefficients, with `uniform_edf` as
  volume emission).
- Nodes that MaterialX defines as node graphs of other nodes (`tiledimage`, `place2d`,
  `colorcorrect`, `hsvadjust`, `checkerboard`, Houdini's `hmtlx` nodes and others) are expanded and translated node
  by node.
- MaterialX 1.38 nodes of old USD files that Houdini still defines: `swizzle`, `atan2_1_38` and
  `atan2` with the old `in1`/`in2` inputs, and `normalmap_1_38` or `normalmap` with the old `space`
  input (object space as Cycles' object space normal map) (untested).
- Karma's pattern nodes in a Karma Material Builder (untested), linked into a MaterialX surface
  or into a Karma Hair: Karma AO (`kma_ao`) and MtlX Ambient Occlusion as Cycles' Ambient
  Occlusion node; Karma Rounded Edge (`kma_roundededge`) as the Bevel node, Round Mask where the
  rounded normal differs; Karma Voronoi Noise 2D/3D (`kma_voronoinoise2d/3d`) as the Voronoi
  Texture (F1 and F2, position * frequency - offset, all four metrics); Karma Ray Switch
  (`kma_rayswitch`) from the Light Path node; Karma Distance (`kma_distance`) as one Raycast along
  the normal; Karma Melanin (`kma_melanin`) with Cycles' melanin model; Karma Tangent Rotate
  (`kma_tangentrotate`) as Vector Rotate; Karma Camera Falloff (its ray direction and normal);
  Karma Ray Import 1.0 (`ray:level` as the Light Path's Ray Depth, `ray:isshadowray` as Is Shadow
  Ray) and 2.0 (`kma_rayimport`, not the 2x2 matrix type): `level`, `isshadowray`, `hitdist`
  (Ray Length), `direction`, `backface`, `hitP`, `hitN`, `hitNg` (not flipped toward the ray, as in
  Karma), their `_facing` and `_facingratio` variants and the `_camera` ones, and `primid`,
  `element` and `hituv` as in the Karma AOVs (see AOVs); other values (time, object ID, velocity,
  curve and fake caustics values) warn and give the node's default;
  Karma's ramps (`kma_ramp_float`, `kma_ramp_color`: Ramp Parameter VOPs in a Karma Material
  Builder, such as the Pyro Shader's density, fire and color ramps) as a Color Ramp of 256 samples
  of the ramp: Constant and Linear keys as in Houdini, Monotone Cubic as a monotone cubic, B-Spline
  as a uniform cubic B-spline of the values, and Catmull-Rom, Bezier and Hermite as Catmull-Rom
  (the spline shapes are not verified against Karma); `t` is clamped to 0..1, so the ends hold;
  Karma Curvature (`kma_curvature`) from two Ambient Occlusion nodes of the object itself within
  Max Distance, one outside the surface (Concave) and one inside it (Convex), about the
  surface's true (faceted) normal unless Normal is connected, each times its
  scale, clamped to 0..1 and with Houdini's `bias()` (the bias kept just inside 0..1); Curvature is Convex -
  Concave, mapped to 0..1 (flat 0.5) unless Space is -1 to 1. A Max Distance of 0 or less is flat.
- Karma Material Properties (untested): of the Karma Material Properties node (`karma:<property>`
  inputs that the Material Library LOP authors on the surface shader), Efficient Emissive Sampling
  sets the Emission Sampling (No: None, Yes: Front and Back, Auto: Auto) and Volume Step Rate the
  volume Step Rate (1 / Karma's rate: Karma's is samples per voxel, Cycles' is voxels per step, and
  Cycles only uses it with Biased volumes). An invalid value (Efficient Emissive Sampling other
  than 0, 1 or 2, a rate of 0 or less) is ignored with a warning. The `config:cycles:` settings win
  over them, and the surface shader's properties over those of the volume shader. The other
  properties have no per-material Cycles setting and are ignored with a warning: the sampling
  qualities, light sampling quality and diffuse/specular multipliers, the limits (Cycles' bounce
  limits are global, see the render settings), uniform volume (Cycles finds homogeneous volumes itself), LPE tag, MtlX image width and blur,
  thin wall at refract limit, caustics and their roughness clamp, internal reflection, and the fake
  caustics settings. The Dielectric Priority sets the Volume Stack Priority (see
  [Nested dielectrics](#nested-dielectrics)).
- Karma AOVs (untested): the Karma AOV node (an `aov:<name>` input of the surface shader) and the
  legacy Karma AOV 1.0 (a `dot` node with the note `aov:<name>`) write their input to the shader
  AOV `<name>`, so the render var Houdini creates for it (source type `raw`) gets it. Not with
  OSL shading, which writes no shader AOVs.
- Geometry nodes read primvars with the same rules as the Cycles Attribute node.

**Limits:**

- Noise, fractal, cell and Worley noise (all output types, Worley's F1, F2, F3 distances and solid
  style) and flake render the same pattern as Karma CPU: the float noise with Cycles' Noise Texture,
  which has MaterialX's hash, the rest with the delegate's MaterialX noise and flake kernel nodes
  (SVM and OSL), ports of MaterialX's reference code. Fractal noise with more than 16 octaves keeps
  16 for the float output; the alpha of `color4`/`vector4` and both channels of `vector2` take their
  octaves as the vector output does. Where the tangent is zero (point clouds), flakes keep the
  shading normal. Karma Voronoi uses Cycles' Voronoi: the same character, but a different
  pattern than Karma's, and no third nearest point (F3, `p3`): the second is used, with a warning.
- Karma's pattern nodes are native code in Karma, so these are approximations: Karma AO and
  Ambient Occlusion sample the whole hemisphere (a cone angle other than 90 and the trace set are
  ignored with a warning); Rounded Edge rounds concave and convex edges in the object itself (mode
  and scope warn, the cusp angle is ignored), and its mask is noisy at the edges; Distance traces
  one ray along the normal (samples, cone angle, mode, object space and trace set are ignored with a
  warning); the Melanin color, the Tangent Rotate direction and the Voronoi frequency and offset
  order are not verified against Karma; Ray Switch sees subsurface exit rays as diffuse
  reflection; Curvature only finds edges and creases closer than Max Distance (convexity needs a
  closed surface behind the edge), and its scale, bias and occlusion weighting are not verified
  against Karma.
- MtlX Curve Adjust (`curveadjust`) is not supported: Houdini's USD libraries do not pass its knots
  to the delegate.
- Directional EDFs (untested): only MDL defines `conical_edf` and `measured_edf`, so Karma may not
  render them. Their color is the radiance at the peak, as for `uniform_edf` (MDL's factor pi is
  left out). `conical_edf` angles are full cone angles, as MDL uses them; with `outer_angle` above
  `inner_angle` a smoothstep falls off from the inner to the outer cone (MDL's falloff differs).
  `measured_edf` reads the IES profile with its nadir along the normal, normalized by its largest
  value; a missing or unreadable IES file emits uniformly, with a warning. The direction is evaluated per shading point: the light tree does not know it, so these
  emitters are noisier than lights.
- The OpenPBR coat is approximated: the base specular under the coat is roughened and reflects
  against the coat IOR as in the OpenPBR graph (untested), but the refraction keeps `specular_ior`,
  and `coat_roughness_anisotropy` and `geometry_coat_tangent` are ignored, with a warning (the coat
  is isotropic). `specular_weight` also scales the metal reflectance (exact at normal incidence
  only), `specular_roughness_anisotropy` is converted to the Principled anisotropy (exact up to
  0.9), and transmission dispersion maps to the Principled dispersion (untested). An OpenPBR
  `transmission_depth` above 0 (or connected) on a closed transmissive surface is an interior
  volume, as in the OpenPBR graph: homogeneous Volume Coefficients with extinction
  -ln(`transmission_color`) / depth (the color is transmitted after a path of `transmission_depth`,
  in scene units), scattering `transmission_scatter` / depth and `transmission_scatter_anisotropy`
  as the phase anisotropy, and the surface untinted. It is the material's volume unless a volume
  terminal is authored (which wins, with a warning). A white `transmission_color` without
  scattering absorbs nothing and builds no volume. Limits: the mesh must be closed (an open mesh
  absorbs everything behind it, as in Karma); textured color, depth or scatter are evaluated at
  volume points, where UVs are undefined; only the first OpenPBR of a material gets a volume, the
  other OpenPBRs of a mix are inside its medium, untinted; in a mixed Cycles/MaterialX network the
  color tints the surface once instead (not squared), with a warning; nested dielectrics with depth
  on both sides absorb twice where their volumes overlap; alpha cutouts (`geometry_opacity` below
  1) still enter the medium and absorb; a partial `transmission_weight` also lightens the base
  color (one Principled base color: its transmission part is white); scattering needs enough
  volume bounces (`karma:object:volumelimit`). A depth of 0 tints every interface (the color
  squared through a closed object). A thin wall ignores the depth and is tinted once per wall,
  like a depth of 0, as Karma renders it. A `transmission_weight` of 0 has no volume. Houdini's
  `standard_surface` graph ignores `transmission_depth`, so it always tints every interface.
- `gltf_pbr` transmission is tinted by `base_color` at every interface (squared through a closed
  object), as in Houdini's graph and Karma. Attenuation (KHR_materials_volume, untested against
  Karma): with `transmission` above 0, a `thickness` above 0 (0 is thin walled) and an
  `attenuation_distance` above 0 (unset is infinite), the inside absorbs
  -ln(`attenuation_color`) / `attenuation_distance` per scene unit, with the same volume limits as
  OpenPBR. A white `attenuation_color` (the default) builds no volume, and a connected `thickness`
  gives the whole object the volume, also where it is 0. Houdini's `gltf_pbr` graph builds this
  volume but leaves it unconnected, so Karma renders the glass without it.
- Disney shaders (untested): the sheen is Cycles' microfiber sheen, the clearcoat a coat of IOR 1.5
  with roughness 1 - gloss (as MaterialX's `disney_principled` graph), and `disney_brdf_2012`'s subsurface
  is subsurface scattering with Cycles' default radius. `disney_bsdf_2015`: a scatter distance above 0
  turns on subsurface scattering, `diffTrans` applies to thin surfaces only, and `flatness` is ignored
  with a warning. Transmission uses the shared roughness (the graph refracts with roughness 0).
  `disney_principled` tints the transmission by `baseColor` at every interface, as its graph and
  Karma do (`baseColor` squared through a closed object); `disney_bsdf_2015` tints by its square
  root, as pbrt-v3. A partly transmissive `disney_principled` also squares the base color of its
  diffuse, subsurface and metal in proportion to `specTrans`.
- BSDF layering (`layer`, LamaLayer): the base is weighted by the throughput of the top, 1 - its
  directional albedo from MaterialX's fits (GGX for `dielectric_bsdf` and `generalized_schlick_bsdf` R,
  Zeltner for `sheen_bsdf`, without tint or color). Conductor, diffuse, translucent and subsurface tops
  hide the base. As in Karma, a base under `dielectric_bsdf` or `generalized_schlick_bsdf` T or RT is not
  seen: LamaLayer of a LamaDielectric over another material renders as the LamaDielectric glass. A
  reflection over the transmission of the same interface (LamaDielectric: the same IOR and normal) adds. Hair tops hide the base. `mix` and `add` combine
  the throughputs as MaterialX; `multiply` (LamaLayer's `topMix`) scales the albedo of the top as
  MaterialX's OSL, with each channel of the weight clamped to 0..1 (then averaged), so `topMix` 0 is the base alone (Karma 22.0.429 renders black there). Cycles'
  multiscatter GGX can differ from the fit by a few % at high roughness (untested).
- `scatter_mode`: `dielectric_bsdf` T is a Refraction BSDF weighted by 1 - Fresnel and RT a Glass
  BSDF. `generalized_schlick_bsdf` T is that refraction with the IOR of the average `color0`, RT
  the Metallic BSDF (F82) plus that refraction (untested).
- Thin film (untested): `thinfilm_thickness` (nanometers) and `thinfilm_ior` of `dielectric_bsdf`,
  `conductor_bsdf` and `generalized_schlick_bsdf` map to the thin film of the Cycles BSDF, so
  **LamaIridescence** renders iridescent. Against a uniform environment its film is invisible, as
  in Karma: it only shows in reflections of lights and objects. On `dielectric_bsdf` and
  `generalized_schlick_bsdf` T alone the film is ignored with a warning (the Refraction BSDF has no
  film); on `generalized_schlick_bsdf` RT only the reflection has it (warned). A `dielectric_bsdf` RT or T
  of IOR 1 (LamaIridescence) is smooth, a constant roughness is ignored with a warning (Cycles cannot
  evaluate a rough refraction at IOR 1). Thicknesses authored in another `unit` than nanometers
  are converted; a `unit` on an input whose definition has none is ignored with a warning. The F82 film of `generalized_schlick_bsdf` can differ slightly in hue from MaterialX's.
  MaterialX 1.38's `thin_film_bsdf` on top of a `layer` applies its film to the base BSDF; over
  other bases, over a base not connected by node name, or not on top of a layer, it is ignored with
  a warning. It is found by node name
  only, not through the inputs of a node graph.
- Thin walls (untested): 1.38's `thin_surface` shows `front_bsdf`/`front_edf` on front faces and
  `back_bsdf`/`back_edf` on back faces (a missing side is black). Under it, and under a `surface`
  with `thin_walled` on, `dielectric_bsdf` RT is Cycles' thin glass (the Principled BSDF's Thin Wall
  transmission) and T, as `generalized_schlick_bsdf` T and RT, is its transmission alone
  (straight through, frosted by the roughness). Subsurface and translucent BSDFs are unchanged.
  MaterialX's GLSL and OSL ignore `thin_walled`; Karma's behaviour is not verified.
- `retroreflective` on `dielectric_bsdf`, `conductor_bsdf` and `generalized_schlick_bsdf` drives
  the Retroreflectivity input of the Cycles BSDF it maps to (the port of Blender PR 163031): the
  reflection bounces back toward the incoming direction, the refraction is unchanged. The input is
  a uniform bool in MaterialX 1.39, so it is a constant per material (untested against Karma).
- `chiang_hair_bsdf`: the TT and TRT roughness follow the R roughness with the default scales (0.5
  and 2), and the average of the three lobe tints weights the whole BSDF. Karma XPU does not render
  this BSDF; Karma CPU does.
- **Karma Hair** (`kma_hair`): Base darkens the dye, Thickness Scale scales the absorption,
  Diffuse mixes in a Diffuse BSDF of Diffuse Color, and Tint weights the whole hair by its average
  (Cycles closures have one scalar weight, so a strongly colored Tint only darkens). These four
  apply when they are values; linked, they keep their authored value. MaterialX nodes linked into
  other Karma Hair inputs (for example an image into Base Color) are translated like in a MaterialX
  material. Roughness Advanced is not supported (a warning says so): Cycles' TT and TRT roughness
  scales are fixed at Karma's defaults. A Karma Material Builder's MaterialX displacement next to a
  Karma Hair surface is translated on its own, so the hair keeps its surface.
- **Karma Fur** (`kma_fur` 1.0 and 2.0, untested): Karma Hair plus an approximation of the medulla.
  A part min(Medulla Radius x IOR, 1) x Medulla Opacity of each fiber keeps only the cuticle
  reflection and scatters in a medulla lobe instead of Chiang's transmission lobes: a Diffuse BSDF
  (back) and a Translucent BSDF (forward), split by Medulla Phase as (1 - phase) / 2 back, with
  Medulla Diffuse moving it to the back. The lobe's color is Karma Melanin's color of the melanin
  (after Thickness Scale) times the dye, darker with Medulla Pigment. Fur 2.0's Wetness is a GGX
  layer of Wetness Color and Roughness over everything, weighted by its Fresnel (Wetness IOR).
  Medulla Radius 0 is Karma Hair. The medulla and wetness inputs apply when they are values (linked:
  their authored value), per-strand randomness does not reach the medulla lobe, and the medulla is
  not verified against Karma (Karma's is an analytic double cylinder). Cuticle Reflectance, Fur
  1.0's extra R lobe (Extra R Color) and the cortex and medulla normals are ignored with a warning.
- **Karma Volume** (`kma_volume`, untested): Cycles' Volume Coefficients of its Absorption,
  Scattering and Emission (per unit length, as `anisotropic_vdf`) and Anisotropy. Secondary Mix
  blends a second Henyey-Greenstein phase of Secondary Anisotropy linearly (two closures, mixed).
  Fields are read by MaterialX nodes linked into these inputs (MtlX Geometry Property Value with
  the field name). The Extinction and Contribution Modifiers (Karma scales them
  after Modifier Start Level volume bounces) have no Cycles equivalent and are ignored with a
  warning.
- **Karma Whitewater** (`kma_whitewater`, untested): the same Volume Coefficients of its
  Absorption, Scattering and Anisotropy. Its reflection about the Gradient (Reflect Color and
  Roughness) has no Cycles volume closure: it is dropped, with a warning unless Reflect Color is
  black, so lit whitewater lacks its highlights.
- Matrix nodes (untested): `matrix33` and `matrix44` values and `constant`s, `transformmatrix` (all four
  signatures, row vector times matrix as in MaterialX), `creatematrix`, `invertmatrix`, `determinant`,
  `transpose`, `add` and `subtract` (also with a float added to every element), `multiply` (matrix product),
  `divide` (times the inverse), `extract` (a row), `ifgreater`, `ifgreatereq`, `ifequal` and `switch`. So the
  cmlib colour transforms (`acescg_to_lin_rec709`, `lin_adobergb_to_lin_rec709`, `lin_displayp3_to_lin_rec709`,
  `srgb_displayp3_to_lin_rec709`) and Houdini's `hmtlxcomplementcolor` are translated. Matrices are built from
  vector math nodes that Cycles folds when they are constant; a matrix cannot be read from a primvar. Karma
  22.0.429 renders `divide`, `subtract` of a float and the `vector2` `transformmatrix` differently from
  MaterialX's GLSL and OSL code, which the delegate follows.
- Hex tiling (untested): MtlX Hex Tiled Image (`hextiledimage`, color3 and color4) and MtlX Hex
  Tiled Normal Map (`hextilednormalmap`) follow MaterialX's code as Karma runs it (the same tiles,
  rotations, scales, offsets and luminance blend; the normal map blends the surface gradients of
  the 3 normals). Karma Hex Tiled Texture (`kma_color_hextiling`, `kma_normalmap_hextiling`, both
  signatures) and Karma Hex Tiled Triplanar (`kma_hextiled_triplanar_color/normal`) follow
  Houdini's viewport port of Karma's code (its own grid, cell noise and contrast curve; its normal
  map blends the normals linearly, unnormalized, scaled by Height) and the triplanar node graphs
  Karma runs. The 3 lookups of each tile are filtered with the ray differentials turned and
  scaled with the tile, as in MaterialX, and have associated alpha (see [Image alpha](#image-alpha);
  a color4 alpha does not unpremultiply the color). A negative Karma `contrast` or `weightexp` counts as 0. A connected
  tangent is used as Karma renders it (Houdini's viewport port negates it). The tangents of the
  triplanar normal map planes follow the surface's true normal in object space, as Karma's
  derivatives of the position do. Not verified against Karma: the Direction input (its angle is
  computed in an orthonormal shading frame) and the object space normal map. Without a texture file the MaterialX nodes output
  their `default`, Karma's color 0 (alpha 1) and the unchanged normal. On mirrored UV islands the
  default bitangent of Hex Tiled Normal Map and of the Karma Direction angle follows the UV
  tangent sign, as Cycles' Normal Map node does.
- Karma Room Map (`kma_roommap`) is a node graph of Houdini's viewport port of it: the window
  frame from `position`, `tangent` and `bitangent` (the `roomP`, `tangentu`, `tangentv` primvars of
  the Room Map Frame SOP), the wall of the box behind the window that the view ray hits looked up
  in the packed room map (Karma Room Lens' layout, UDIM tiles by Room Offset), the enabled slices
  laid over it with their alpha, the fallback outside the window and black from behind, and the
  `normal` and `texcoord` outputs. The default file is found in `$HFS/houdini/pic`. Assumes an
  orthogonal frame (Room Map Frame's); slices with connected positions keep their declared order.
  With World Space on, the room stays in object units in a scaled object, like Karma's. World
  Space, the slice toggles, Room Offset and the slice offsets are read as constants (a connected
  one warns); the offsets pick other tiles of a `<UDIM>` file only (warned otherwise: a single
  image clamps to its edge pixels).
- Arrays (`arrayappend`) are not supported.
  Unsupported nodes output zero (an unsupported matrix node outputs the identity) and print a warning. A
  matrix value that does not parse is also read as the identity, with a warning.
- Editing any parameter of a MaterialX material rebuilds the whole Cycles shader.

To see what the delegate receives, set the environment variable `HD_CYCLES_MTLX_DEBUG=1`; each
MaterialX document is then printed to the console.

## Material override

To check the lighting with every material replaced, for example a clay render, set **Material
Override** in the render settings (Override panel) to `clay` or to a material prim path. See
[render-settings.md](render-settings.md#override).

## Materials and Cryptomatte

Cycles shaders are named after the material prim path, which is the name the CryptoMaterial layer
uses. See [aovs.md](aovs.md#cryptomatte).
