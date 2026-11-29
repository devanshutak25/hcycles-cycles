# Shader node reference

Every Cycles shader node of the USD Cycles Material Builder, grouped like its Tab menu.
Generated from the Cycles node registry and Blender's node layouts by
`src/hydra/houdini/src/node_help.py`, the same data that builds the nodes; do not edit
by hand. **Parameter** is the Houdini parameter name (the USD input is `inputs:<name>`).
Ranges are the slider ranges of the node; *minimum* and *maximum* are enforced limits.
Angles are shown in degrees and written to USD in radians. Inputs without a default are
shader inputs (connect another shader node). Pressing F1 on a node shows the same
list in Houdini's help browser.

See [materials.md](materials.md) for how to use the nodes.

## Cycles > Color

### Cycles Blackbody

Node type `cycles_blackbody`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Temperature | `temperature` | 6500 | slider 800 to 12000, minimum 800 | Float |

### Cycles Brightness/Contrast

Node type `cycles_brightness_contrast`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 1, 1, 1 |  | Color |
| Brightness | `bright` | 0 | slider -1 to 1 | Float |
| Contrast | `contrast` | 0 | slider -1 to 1 | Float |

### Cycles Combine Color

Node type `cycles_combine_color`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Red | `r` | 0 | 0 to 1 | Float |
| Green | `g` | 0 | 0 to 1 | Float |
| Blue | `b` | 0 | 0 to 1 | Float |
| Type | `color_type` | RGB | RGB, HSV, Hsl | Menu |

### Cycles Gamma

Node type `cycles_gamma`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 1, 1, 1 |  | Color |
| Gamma | `gamma` | 1 | 0.001 to 10 | Float |

### Cycles Hue/Saturation/Value

Node type `cycles_hsv`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Hue | `hue` | 0.5 | 0 to 1 | Float |
| Saturation | `saturation` | 1 | 0 to 2 | Float |
| Value | `value` | 1 | 0 to 2 | Float |
| Factor | `fac` | 1 | 0 to 1 | Float |
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |

### Cycles Invert Color

Node type `cycles_invert`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Factor | `fac` | 1 | 0 to 1 | Float |
| Color | `color` | 0, 0, 0 |  | Color |

### Cycles Light Falloff

Node type `cycles_light_falloff`. Outputs: Quadratic, Linear, Constant.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Strength | `strength` | 100 | slider 0 to 1000, minimum 0 | Float |
| Smooth | `smooth` | 0 | slider 0 to 1, minimum 0 | Float |

### Cycles Mix (Legacy)

Node type `cycles_mix`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Blending Mode | `mix_type` | Mix | Mix, Darken, Multiply, Color Burn, Lighten, Screen, Color Dodge, Add, Overlay, Soft Light, Linear Light, Difference, Exclusion, Subtract, Divide, Hue, Saturation, Color, Value | Menu |
| Clamp | `use_clamp` | Off |  | Clamp result of the node to 0.0 to 1.0 range |
| Factor | `fac` | 0.5 | 0 to 1 | Float |
| Color1 | `color1` | 0.5, 0.5, 0.5 |  | Color |
| Color2 | `color2` | 0.5, 0.5, 0.5 |  | Color |

### Cycles Mix

Node type `cycles_mix_color`. Outputs: Result.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Blending Mode | `blend_type` | Mix | Mix, Darken, Multiply, Color Burn, Lighten, Screen, Color Dodge, Add, Overlay, Soft Light, Linear Light, Difference, Exclusion, Subtract, Divide, Hue, Saturation, Color, Value | Menu |
| Clamp Factor | `use_clamp` | On |  | Clamp the factor to [0,1] range |
| Clamp Result | `use_clamp_result` | Off |  | Clamp the result to [0,1] range |
| Factor | `fac` | 1 | 0 to 1 | Float |
| A | `a` | 0.5, 0.5, 0.5 |  | Color |
| B | `b` | 0.5, 0.5, 0.5 |  | Color |

### Cycles RGB Curves

Node type `cycles_rgb_curves`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| C | `curves_c` | ramp |  | Float |
| R | `curves_r` | ramp |  | Float |
| G | `curves_g` | ramp |  | Float |
| B | `curves_b` | ramp |  | Float |
| Factor | `fac` | 1 | 0 to 1 | Float |
| Color | `value` | 1, 1, 1 |  | Color |
| Min X | `min_x` | 0 |  | Float |
| Max X | `max_x` | 1 |  | Float |
| Extrapolate | `extrapolate` | On |  | Boolean |

### Cycles Color Ramp

Node type `cycles_rgb_ramp`. Outputs: Color, Alpha.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color Ramp | `ramp` | ramp |  | Float |
| Alpha | `ramp_alpha` | ramp |  | Float |
| Factor | `fac` | 0.5 | 0 to 1 | Float |

### Cycles RGB to BW

Node type `cycles_rgb_to_bw`. Outputs: Val.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 0.5, 0.5, 0.5 |  | Color |

### Cycles Separate Color

Node type `cycles_separate_color`. Outputs: Red, Green, Blue.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Type | `color_type` | RGB | RGB, HSV, Hsl | Menu |

### Cycles Wavelength

Node type `cycles_wavelength`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Wavelength | `wavelength` | 500 | 380 to 780 | Float |

## Cycles > Displacement

### Cycles Bump

Node type `cycles_bump`. Outputs: Normal.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Invert | `invert` | Off |  | Invert the bump mapping direction to push into the surface instead of out |
| Strength | `strength` | 1 | 0 to 1 | Float |
| Distance | `distance` | 0.001 | slider 0 to 1, minimum 0 | Float |
| Filter Width | `filter_width` | 0.1 | 0.001 to 10 | Float |
| Height | `height` | 1 | slider 0 to 10 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Displacement

Node type `cycles_displacement`. Outputs: Displacement.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Space | `space` | Object Space | Object Space, World Space | Space of the input height |
| Height | `height` | 0 | slider 0 to 1, minimum 0 | Float |
| Midlevel | `midlevel` | 0.5 | slider 0 to 1, minimum 0 | Float |
| Scale | `scale` | 0.01 | slider 0 to 1, minimum 0 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Normal Map

Node type `cycles_normal_map`. Outputs: Normal.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Space | `space` | Tangent Space | Tangent Space, Object Space, World Space, Blender Object Space, Blender World Space | Space of the input normal |
| UV Map | `attribute` | (empty) |  | UV Map for tangent space maps |
| Mode | `convention` | OpenGL | OpenGL, DirectX | OpenGL or DirectX |
| Base | `base` | Displaced Base | Original Base, Displaced Base | Base surface that the normal map is applied relative to, when displacement is used |
| Strength | `strength` | 1 | 0 to 10 | Float |
| Color | `color` | 0.5, 0.5, 1 |  | Color |

### Cycles Vector Displacement

Node type `cycles_vector_displacement`. Outputs: Displacement.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Space | `space` | Tangent Space | Tangent Space, Object Space, World Space | Space of the input height |
| Vector | `vector` | 0.8, 0.8, 0.8 |  | Color |
| Midlevel | `midlevel` | 0 | slider 0 to 1, minimum 0 | Float |
| Scale | `scale` | 0.01 | slider 0 to 1, minimum 0 | Float |
| Attribute | `attribute` | (empty) |  | String |

## Cycles > Input

### Cycles Ambient Occlusion

Node type `cycles_ambient_occlusion`. Outputs: Color, AO.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Samples | `samples` | 16 | 1 to 128 | Number of rays to trace per shader evaluation |
| Inside | `inside` | Off |  | Trace rays towards the inside of the object |
| Only Local | `only_local` | Off |  | Only consider the object itself when computing AO |
| Color | `color` | 1, 1, 1 |  | Color |
| Distance | `distance` | 1 | slider 0 to 10, minimum 0 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Attribute

Node type `cycles_attribute`. Outputs: Color, Vector, Fac, Alpha.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Attribute Name | `attribute` | (empty) |  | String |
| Missing | `missing` | 0, 0, 0 |  | Color |
| Missing Alpha | `missing_alpha` | 1 |  | Float |

### Cycles Bevel

Node type `cycles_bevel`. Outputs: Normal.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Samples | `samples` | 4 | slider 2 to 16, minimum 2 | Number of rays to trace per shader evaluation |
| Radius | `radius` | 0.05 | slider 0 to 1, minimum 0 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Camera Data

Node type `cycles_camera_info`. Outputs: View Vector, View Z Depth, View Distance.


### Cycles Dome Texture

Node type `cycles_dome_texture`. Outputs: Color.


### Cycles Fresnel

Node type `cycles_fresnel`. Outputs: Fac.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| IOR | `IOR` | 1.5 | slider 0 to 3, minimum 0 | Float |

### Cycles Geometry

Node type `cycles_geometry`. Outputs: Position, Normal, Tangent, True Normal, Incoming, Parametric, Backfacing, Pointiness, Random Per Island.


### Cycles Curves Info

Node type `cycles_hair_info`. Outputs: Is Strand, Intercept, Length, Thickness, Tangent Normal, Random.


### Cycles Layer Weight

Node type `cycles_layer_weight`. Outputs: Fresnel, Facing.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Blend | `blend` | 0.5 | 0 to 1 | Float |

### Cycles Light Path

Node type `cycles_light_path`. Outputs: Is Camera Ray, Is Shadow Ray, Is Diffuse Ray, Is Glossy Ray, Is Singular Ray, Is Reflection Ray, Is Transmission Ray, Is Volume Scatter Ray, Ray Length, Ray Depth, Diffuse Depth, Glossy Depth, Transparent Depth, Transmission Depth, Portal Depth.


### Cycles Object Info

Node type `cycles_object_info`. Outputs: Location, Color, Alpha, Object Index, Material Index, Random.


### Cycles Particle Info

Node type `cycles_particle_info`. Outputs: Index, Random, Age, Lifetime, Location, Size, Velocity, Angular Velocity.


### Cycles Point Info

Node type `cycles_point_info`. Outputs: Position, Radius, Random.


### Cycles Raycast

Node type `cycles_raycast`. Outputs: Is Hit, Self Hit, Hit Distance, Hit Position, Hit Normal, Attribute1, Attribute1 Fac, Attribute1 Alpha, Attribute2, Attribute2 Fac, Attribute2 Alpha, Attribute3, Attribute3 Fac, Attribute3 Alpha, Attribute4, Attribute4 Fac, Attribute4 Alpha.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Only Local | `only_local` | Off |  | Only raycast against the object itself |
| Length | `length` | 1 | slider 0 to 10 | Float |
| Attributes > Attribute 1 | `attribute1` |  |  | Name of an attribute to read at the hit point |
| Attributes > Attribute 2 | `attribute2` |  |  | Name of an attribute to read at the hit point |
| Attributes > Attribute 3 | `attribute3` |  |  | Name of an attribute to read at the hit point |
| Attributes > Attribute 4 | `attribute4` |  |  | Name of an attribute to read at the hit point |

### Cycles Scene Time

Node type `cycles_scene_time`. Outputs: Seconds, Frame.


### Cycles Tangent

Node type `cycles_tangent`. Outputs: Tangent.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Direction | `direction_type` | Radial | Radial, UV Map | Method to use for the tangent |
| Axis | `axis` | Z | X, Y, Z | Axis for radial tangents |
| UV Map | `attribute` | (empty) |  | UV Map for tangent generated from UV |

### Cycles Texture Coordinate

Node type `cycles_texture_coordinate`. Outputs: Generated, Normal, UV, Object, Camera, Window, Reflection.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| From Instancer | `from_dupli` | Off |  | Use the parent of the instance object if possible |

### Cycles UV Map

Node type `cycles_uvmap`. Outputs: UV.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| From Instancer | `from_dupli` | Off |  | Use the parent of the instance object if possible |
| UV Map | `attribute` | (empty) |  | UV coordinates to be used for mapping |

### Cycles Color Attribute

Node type `cycles_vertex_color`. Outputs: Color, Alpha.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color Attribute | `layer_name` | (empty) |  | Color Attribute |

### Cycles Volume Info

Node type `cycles_volume_info`. Outputs: Color, Density, Flame, Temperature.


### Cycles Wireframe

Node type `cycles_wireframe`. Outputs: Fac.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Pixel Size | `use_pixel_size` | Off |  | Use screen pixel size instead of world units |
| Size | `size` | 0.01 | slider 0 to 1, minimum 0 | Float |

## Cycles > Input > Constant

### Cycles Color

Node type `cycles_color`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `value` | 0, 0, 0 |  | Color |

### Cycles Value

Node type `cycles_value`. Outputs: Value.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Value | `value` | 0 |  | Float |

## Cycles > Output

### Cycles AOV Output

Node type `cycles_aov_output`. Outputs: none.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Name | `name` | (empty) |  | Name of the AOV that this output writes to |
| Color | `color` | 0, 0, 0 |  | Color |
| Value | `value` | 0 | slider 0 to 1 | Float |

## Cycles > Shader

### Cycles Volume Absorption

Node type `cycles_absorption_volume`. Outputs: Volume.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Density | `density` | 1 | slider 0 to 10, minimum 0 | Float |

### Cycles Add Shader

Node type `cycles_add_closure`. Outputs: Closure.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Shader | `closure1` |  |  | Shader input |
| Shader | `closure2` |  |  | Shader input |

### Cycles Background

Node type `cycles_background_shader`. Outputs: Background.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Strength | `strength` | 1 | slider 0 to 10, minimum 0 | Float |

### Cycles Diffuse BSDF

Node type `cycles_diffuse_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Roughness | `roughness` | 0 | 0 to 1 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Emission

Node type `cycles_emission`. Outputs: Emission.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 1, 1, 1 |  | Color |
| Strength | `strength` | 1 | slider 0 to 10, minimum 0 | Float |

### Cycles Glass BSDF

Node type `cycles_glass_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Distribution | `distribution` | Multiscatter GGX | Beckmann, GGX, Multiscatter GGX | Light scattering distribution on rough surface |
| Color | `color` | 1, 1, 1 |  | Color |
| Roughness | `roughness` | 0 | 0 to 1 | Float |
| Anisotropy | `anisotropy` | 0 | -1 to 1 | Float |
| Rotation | `rotation` | 0 | 0 to 1 | Float |
| IOR | `IOR` | 1.5 | slider 0 to 3, minimum 0 | Float |
| Retroreflectivity | `retroreflectivity` | 0 | 0 to 1 | Probability that the specular reflection is sent back toward the incoming direction, like a retroreflective coating. Refraction never retroreflects |
| Normal | `normal` | 0, 0, 0 |  | Normal |
| Tangent | `tangent` | 0, 0, 0 |  | Vector |
| Dispersion Scale | `dispersion_scale` | 0 |  | Float |
| Dispersion Abbe Number | `dispersion_abbe_number` | 20 |  | Float |
| Thin Film > Thin Film Thickness | `thin_film_thickness` | 0 | slider 0 to 1000, minimum 0 | Float |
| Thin Film > Thin Film IOR | `thin_film_ior` | 1.33 | slider 1 to 3, minimum 1 | Float |

### Cycles Glossy BSDF

Node type `cycles_glossy_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Distribution | `distribution` | Multiscatter GGX | Beckmann, GGX, Ashikhmin-Shirley, Multiscatter GGX | Light scattering distribution on rough surface |
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Roughness | `roughness` | 0.5 | 0 to 1 | Float |
| Anisotropy | `anisotropy` | 0 | -1 to 1 | Float |
| Rotation | `rotation` | 0 | 0 to 1 | Float |
| Retroreflectivity | `retroreflectivity` | 0 | 0 to 1 | Probability that the specular reflection is sent back toward the incoming direction, like a retroreflective coating. Refraction never retroreflects |
| Normal | `normal` | 0, 0, 0 |  | Normal |
| Tangent | `tangent` | 0, 0, 0 |  | Vector |

### Cycles Hair BSDF

Node type `cycles_hair_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Component | `component` | Reflection | Reflection, Transmission | Hair BSDF component to use |
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Offset | `offset` | 0 | -90 to 90 | Float, degrees |
| RoughnessU | `roughness_u` | 0.1 | 0 to 1 | Float |
| RoughnessV | `roughness_v` | 1 | 0 to 1 | Float |
| Tangent | `tangent` | 0, 0, 0 |  | Vector |

### Cycles Holdout

Node type `cycles_holdout`. Outputs: Holdout.


### Cycles Metallic BSDF

Node type `cycles_metallic_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Distribution | `distribution` | Multiscatter GGX | Beckmann, GGX, Multiscatter GGX | Light scattering distribution on rough surface |
| Fresnel Type | `fresnel_type` | F82 Tint | Physical Conductor, F82 Tint | Fresnel method used to tint the metal |
| Base Color | `color` | 0.617, 0.577, 0.54 |  | Color |
| Edge Tint | `edge_tint` | 0.695, 0.726, 0.77 |  | Color |
| IOR | `ior` | 2.757, 2.513, 2.231 |  | Vector |
| Extinction | `k` | 3.867, 3.404, 3.009 |  | Vector |
| Roughness | `roughness` | 0.5 | 0 to 1 | Float |
| Anisotropy | `anisotropy` | 0 | 0 to 1 | Float |
| Rotation | `rotation` | 0 | 0 to 1 | Float |
| Retroreflectivity | `retroreflectivity` | 0 | 0 to 1 | Probability that the specular reflection is sent back toward the incoming direction, like a retroreflective coating. Refraction never retroreflects |
| Normal | `normal` | 0, 0, 0 |  | Normal |
| Tangent | `tangent` | 0, 0, 0 |  | Vector |
| Thin Film > Thin Film Thickness | `thin_film_thickness` | 0 | slider 0 to 1000, minimum 0 | Float |
| Thin Film > Thin Film IOR | `thin_film_ior` | 1.33 | slider 1 to 3, minimum 1 | Float |

### Cycles Mix Shader

Node type `cycles_mix_closure`. Outputs: Closure.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Factor | `fac` | 0.5 | 0 to 1 | Float |
| Shader | `closure1` |  |  | Shader input |
| Shader | `closure2` |  |  | Shader input |

### Cycles Mix Closure Weight

Node type `cycles_mix_closure_weight`. Outputs: Weight1, Weight2.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Weight | `weight` | 1 |  | Float |
| Fac | `fac` | 1 |  | Float |

### Cycles OpenPBR

Node type `cycles_open_pbr_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Base > Base Weight | `base_weight` | 1 | 0 to 1 | Scalar multiplier of the Base Color |
| Base > Base Color | `base_color` | 0.8, 0.8, 0.8 |  | Color of the diffuse lobe, and the metallic reflection at normal incidence |
| Base > Base Metalness | `base_metalness` | 0 | 0 to 1 | Blends between dielectric and metallic components. At 0.0 the material is fully dielectric, at 1.0 it is fully metallic |
| Base > Base Diffuse Roughness | `base_diffuse_roughness` | 0 | 0 to 1 | Roughness of the diffuse lobe. 0.0 is perfect Lambertian reflection, 1.0 is fully Oren-Nayar |
| Specular > Specular Weight | `specular_weight` | 1 | slider 0 to 1, minimum 0 | Modulates the dielectric reflectivity at normal incidence, and the metallic reflection lobe. When it is 0.0, the specular reflection disappears entirely; when above 1.0, the reflectivity is increased above the level specified by Specular IOR |
| Specular > Specular Color | `specular_color` | 1, 1, 1 |  | Tints the dielectric reflection lobe, and the metallic reflection at near-grazing incidence |
| Specular > Specular Roughness | `specular_roughness` | 0.3 | 0 to 1 | Specifies microfacet roughness for both dielectric and metallic components. 0.0 is perfect mirror reflection, 1.0 is completely rough |
| Specular > Specular Roughness Anisotropy | `specular_roughness_anisotropy` | 0 | 0 to 1 | Amount of anisotropy for glossy, transmission and metallic components. Higher values give elongated highlights along the tangent direction |
| Specular > Specular IOR | `specular_ior` | 1.5 | slider 1 to 3, minimum 1 | Controls the refractive index of the dielectric. For most materials, the IOR is between 1.0 (vacuum and air) and 4.0 (germanium). The default value of 1.5 is a good approximation for glass |
| Transmission > Transmission Weight | `transmission_weight` | 0 | 0 to 1 | Blends between transmission and other opaque components (glossy-diffuse and subsurface) |
| Transmission > Transmission Color | `transmission_color` | 1, 1, 1 |  | Tint the dielectric refraction |
| Transmission > Transmission Depth | `transmission_depth` | 0 | slider 0 to 1, minimum 0 | Controls the depth into the medium at which the transmission color is realized; if zero, interior medium is absent, and transmission color acts as a constant (on-surface) transmission tint |
| Transmission > Transmission Scatter | `transmission_scatter` | 0, 0, 0 |  | Scattering coefficient of the interior medium |
| Transmission > Transmission Scatter Anisotropy | `transmission_scatter_anisotropy` | 0 | -1 to 1 | Directionality of the scattering of the interior medium. Zero is isotropic, negative is backward, positive is forward |
| Transmission > Transmission Dispersion Scale | `transmission_dispersion_scale` | 0 | 0 to 1 | Linearly scales the amount of dispersion |
| Transmission > Transmission Dispersion Abbe Number | `transmission_dispersion_abbe_number` | 20 | slider 9 to 91 | Abbe number of the base dielectric medium. Smaller number gives stronger dispersion |
| Subsurface > Subsurface Weight | `subsurface_weight` | 0 | 0 to 1 | Blends between diffuse-glossy and subsurface components |
| Subsurface > Subsurface Color | `subsurface_color` | 0.8, 0.8, 0.8 |  | The observed reflection albedo color of the subsurface |
| Subsurface > Subsurface Radius | `subsurface_radius` | 1 | slider 0 to 1, minimum 0 | The average distance that a ray travels through the medium before being absorbed or scattered. Together with Subsurface Radius Scale, this controls the apparent density of the medium |
| Subsurface > Subsurface Radius Scale | `subsurface_radius_scale` | 1, 0.5, 0.25 |  | Multiplier to Subsurface Radius per color channel. The default value approximates Rayleigh scattering |
| Subsurface > Subsurface Scatter Anisotropy | `subsurface_scatter_anisotropy` | 0 | -1 to 1 | Directionality of scattering within the subsurface medium. Zero scatters uniformly in all directions, positive values scatter more in the forward direction, and negative values scatter more backwards. For example, skin has been measured to have an anisotropy of 0.8 |
| Coat > Coat Weight | `coat_weight` | 0 | 0 to 1 | Coverage weight of the coat layer |
| Coat > Coat Color | `coat_color` | 1, 1, 1 |  | Observed tint color of the underlying base at normal incidence due to absorption in the coat |
| Coat > Coat Roughness | `coat_roughness` | 0 | 0 to 1 | Roughness of the coat layer |
| Coat > Coat Roughness Anisotropy | `coat_roughness_anisotropy` | 0 | 0 to 1 | Anisotropy of the coat layer |
| Coat > Coat IOR | `coat_ior` | 1.6 | slider 1 to 3, minimum 1 | Refractive index of the coat layer |
| Coat > Coat Darkening | `coat_darkening` | 1 | 0 to 1 | Default to 1 for physically correct darkening effect due to internal reflections in the coat. When set to 0, the base albedo is boosted so that the observed coated color matches the specified base layer color |
| Fuzz > Fuzz Weight | `fuzz_weight` | 0 | 0 to 1 | Coverage weight of the fuzz layer |
| Fuzz > Fuzz Color | `fuzz_color` | 1, 1, 1 |  | Color of the fuzz reflection |
| Fuzz > Fuzz Roughness | `fuzz_roughness` | 0.5 | 0 to 1 | Controls how fiber-like the fuzz layer is. At low roughness the fuzz produces a high-sheen fabric appearance, while at high roughness it produces a dusty appearance |
| Emission > Emission Luminance | `emission_luminance` | 0 | slider 0 to 1, minimum 0 | Emission luminance, in cd/m^2 (aka. nits) |
| Emission > Emission Color | `emission_color` | 1, 1, 1 |  | Color of light emission from the surface |
| Thin Film > Thin Film Weight | `thin_film_weight` | 0 | 0 to 1 | Coverage weight of the thin film |
| Thin Film > Thin Film Thickness | `thin_film_thickness` | 0.5 | slider 0 to 1, minimum 0 | Thickness of the thin film in micrometers |
| Thin Film > Thin Film IOR | `thin_film_ior` | 1.4 | slider 1 to 3, minimum 1 | Refractive index of the thin film |
| Geometry > Geometry Opacity | `geometry_opacity` | 1 | 0 to 1 | Controls the transparency of the material, at 0.0 it is fully transparent, and at 1.0 fully opaque |
| Geometry > Geometry Thin Walled | `geometry_thin_walled` | 0 | 0 to 1 | When enabled, the geometry becomes a thin structure with the same material on both sides. Useful for modeling thin objects such as window, papers and leaves |
| Geometry > Geometry Normal | `geometry_normal` | 0, 0, 0 |  | Shading normal of the base layer |
| Geometry > Geometry Tangent | `geometry_tangent` | 0, 0, 0 |  | Tangent direction of the anisotropy on the base layer |
| Geometry > Geometry Coat Normal | `geometry_coat_normal` | 0, 0, 0 |  | Shading normal of the coat layer |
| Geometry > Geometry Coat Tangent | `geometry_coat_tangent` | 0, 0, 0 |  | Tangent direction of the anisotropy on the coat layer |

### Cycles Principled BSDF

Node type `cycles_principled_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Base Color | `base_color` | 0.8, 0.8, 0.8 |  | Color |
| Metallic | `metallic` | 0 | 0 to 1 | Float |
| Roughness | `roughness` | 0.5 | 0 to 1 | Float |
| IOR | `ior` | 1.5 | slider 1 to 3, minimum 1 | Float |
| Alpha | `alpha` | 1 | 0 to 1 | Float |
| Thin Wall | `thin_wall` | 0 |  | Int |
| Normal | `normal` | 0, 0, 0 |  | Normal |
| Diffuse > Diffuse Roughness | `diffuse_roughness` | 0 | 0 to 1 | Float |
| Subsurface > Subsurface Method | `subsurface_method` | Random Walk | Christensen-Burley, Random Walk, Random Walk (Skin), Random Walk (Legacy) | Method for rendering subsurface scattering |
| Subsurface > Subsurface Weight | `subsurface_weight` | 0 | 0 to 1 | Float |
| Subsurface > Subsurface Radius | `subsurface_radius` | 1, 0.2, 0.1 |  | Vector |
| Subsurface > Subsurface Scale | `subsurface_scale` | 0.005 | 0 to 10 | Float |
| Subsurface > Subsurface IOR | `subsurface_ior` | 1.4 | 1.01 to 3.8 | Float |
| Subsurface > Subsurface Anisotropy | `subsurface_anisotropy` | 0 | -1 to 1 | Float |
| Specular > Distribution | `distribution` | Multiscatter GGX | GGX, Multiscatter GGX | Light scattering distribution on rough surface |
| Specular > Specular IOR Level | `specular_ior_level` | 0.5 | 0 to 1 | Float |
| Specular > Specular Tint | `specular_tint` | 1, 1, 1 |  | Color |
| Specular > Anisotropic | `anisotropic` | 0 | 0 to 1 | Float |
| Specular > Anisotropic Rotation | `anisotropic_rotation` | 0 | 0 to 1 | Float |
| Specular > Retroreflectivity | `retroreflectivity` | 0 | 0 to 1 | Probability that the specular reflection is sent back toward the incoming direction, like a retroreflective coating. Refraction never retroreflects |
| Specular > Tangent | `tangent` | 0, 0, 0 |  | Normal |
| Transmission > Transmission Weight | `transmission_weight` | 0 | 0 to 1 | Float |
| Transmission > Transmission Dispersion Scale | `transmission_dispersion_scale` | 0 | 0 to 1 | Float |
| Transmission > Transmission Dispersion Abbe Number | `transmission_dispersion_abbe_number` | 20 | 9 to 91 | Float |
| Coat > Coat Weight | `coat_weight` | 0 | 0 to 1 | Float |
| Coat > Coat Roughness | `coat_roughness` | 0.03 | 0 to 1 | Float |
| Coat > Coat IOR | `coat_ior` | 1.5 | 1 to 4 | Float |
| Coat > Coat Tint | `coat_tint` | 1, 1, 1 |  | Color |
| Coat > Coat Normal | `coat_normal` | 0, 0, 0 |  | Normal |
| Sheen > Sheen Weight | `sheen_weight` | 0 | 0 to 1 | Float |
| Sheen > Sheen Roughness | `sheen_roughness` | 0.5 | 0 to 1 | Float |
| Sheen > Sheen Tint | `sheen_tint` | 1, 1, 1 |  | Color |
| Emission > Emission Color | `emission_color` | 1, 1, 1 |  | Color |
| Emission > Emission Strength | `emission_strength` | 0 | slider 0 to 1, minimum 0 | Float |
| Thin Film > Thin Film Thickness | `thin_film_thickness` | 0 | slider 0 to 1000, minimum 0 | Float |
| Thin Film > Thin Film IOR | `thin_film_ior` | 1.33 | slider 1 to 3, minimum 1 | Float |

### Cycles Principled Hair BSDF

Node type `cycles_principled_hair_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Scattering model | `model` | Chiang | Chiang, Huang | Select from Chiang or Huang model |
| Color Parametrization | `parametrization` | Direct Coloring | Absorption Coefficient, Melanin Concentration, Direct Coloring | Select the shader's color parametrization |
| Color | `color` | 0.017513, 0.005763, 0.002059 |  | Color |
| Melanin | `melanin` | 0.8 | 0 to 1 | Float |
| Melanin Redness | `melanin_redness` | 1 | 0 to 1 | Float |
| Tint | `tint` | 1, 1, 1 |  | Color |
| Absorption Coefficient | `absorption_coefficient` | 0.245531, 0.52, 1.365 |  | Vector |
| Aspect Ratio | `aspect_ratio` | 0.85 | 0 to 1 | Float |
| Roughness | `roughness` | 0.3 | 0 to 1 | Float |
| Radial Roughness | `radial_roughness` | 0.3 | 0 to 1 | Float |
| Coat | `coat` | 0 | 0 to 1 | Float |
| IOR | `ior` | 1.55 | slider 0 to 3, minimum 0 | Float |
| Offset | `offset` | 2 | -90 to 90 | Float, degrees |
| Random Color | `random_color` | 0 | 0 to 1 | Float |
| Random Roughness | `random_roughness` | 0 | 0 to 1 | Float |
| Random | `random` | 0 | slider -1 to 1 | Float |
| Reflection | `R` | 1 | 0 to 1 | Float |
| Transmission | `TT` | 1 | 0 to 1 | Float |
| Secondary Reflection | `TRT` | 1 | 0 to 1 | Float |

### Cycles Principled Volume

Node type `cycles_principled_volume`. Outputs: Volume.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 0.5, 0.5, 0.5 |  | Color |
| Color Attribute | `color_attribute` | (empty) |  | String |
| Density | `density` | 1 | slider 0 to 10, minimum 0 | Float |
| Density Attribute | `density_attribute` | density |  | String |
| Anisotropy | `anisotropy` | 0 | -1 to 1 | Float |
| Absorption Color | `absorption_color` | 0, 0, 0 |  | Color |
| Emission Strength | `emission_strength` | 0 | slider 0 to 1, minimum 0 | Float |
| Emission Color | `emission_color` | 1, 1, 1 |  | Color |
| Blackbody Intensity | `blackbody_intensity` | 0 | 0 to 1 | Float |
| Blackbody Tint | `blackbody_tint` | 1, 1, 1 |  | Color |
| Temperature | `temperature` | 1000 | slider 0 to 6500, minimum 0 | Float |
| Temperature Attribute | `temperature_attribute` | temperature |  | String |

### Cycles Ray Portal BSDF

Node type `cycles_ray_portal_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 1, 1, 1 |  | Color |
| Position | `position` | 0, 0, 0 |  | Vector |
| Direction | `direction` | 0, 0, 0 |  | Vector |

### Cycles Refraction BSDF

Node type `cycles_refraction_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Distribution | `distribution` | Beckmann | Beckmann, GGX | Light scattering distribution on rough surface |
| Color | `color` | 1, 1, 1 |  | Color |
| Roughness | `roughness` | 0 | 0 to 1 | Float |
| IOR | `IOR` | 1.45 | slider 0 to 3, minimum 0 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Volume Scatter

Node type `cycles_scatter_volume`. Outputs: Volume.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Phase | `phase` | Henyey-Greenstein | Henyey-Greenstein, Fournier-Forand, Draine, Rayleigh, Mie | Phase function for the scattered light |
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Density | `density` | 1 | slider 0 to 10, minimum 0 | Float |
| Anisotropy | `anisotropy` | 0 | -1 to 1 | Float |
| IOR | `IOR` | 1.33 | 1 to 2 | Float |
| Backscatter | `backscatter` | 0.1 | 0 to 0.5 | Float |
| Alpha | `alpha` | 0.5 | slider 0 to 1, minimum 0 | Float |
| Diameter | `diameter` | 20 | 0 to 50 | Float |

### Cycles Sheen BSDF

Node type `cycles_sheen_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Distribution | `distribution` | Microfiber | Ashikhmin, Microfiber | Sheen shading model |
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Roughness | `roughness` | 0.5 | 0 to 1 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Subsurface Scattering

Node type `cycles_subsurface_scattering`. Outputs: BSSRDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Method | `method` | Random Walk | Christensen-Burley, Random Walk, Random Walk (Skin), Random Walk (Legacy) | Method for rendering subsurface scattering |
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Scale | `scale` | 0.005 | slider 0 to 1, minimum 0 | Float |
| Radius | `radius` | 1, 0.2, 0.1 |  | Vector |
| IOR | `subsurface_ior` | 1.4 | 1.01 to 3.8 | Float |
| Roughness | `subsurface_roughness` | 1 | 0 to 1 | Float |
| Anisotropy | `subsurface_anisotropy` | 0 | -1 to 1 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Toon BSDF

Node type `cycles_toon_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Component | `component` | Diffuse | Diffuse, Glossy | Toon BSDF component to use |
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Size | `size` | 0.5 | 0 to 1 | Float |
| Smooth | `smooth` | 0 | 0 to 1 | Float |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Translucent BSDF

Node type `cycles_translucent_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 0.8, 0.8, 0.8 |  | Color |
| Normal | `normal` | 0, 0, 0 |  | Normal |

### Cycles Transparent BSDF

Node type `cycles_transparent_bsdf`. Outputs: BSDF.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Color | `color` | 1, 1, 1 |  | Color |

### Cycles Volume Coefficients

Node type `cycles_volume_coefficients`. Outputs: Volume.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Absorption > Absorption Coefficients | `absorption_coeffs` | 1, 1, 1 |  | Vector |
| Scatter > Phase | `phase` | Henyey-Greenstein | Henyey-Greenstein, Fournier-Forand, Draine, Rayleigh, Mie | Phase function for the scattered light |
| Scatter > Scatter Coefficients | `scatter_coeffs` | 1, 1, 1 |  | Vector |
| Scatter > Anisotropy | `anisotropy` | 0 | -1 to 1 | Float |
| Scatter > IOR | `IOR` | 1.33 | 1 to 2 | Float |
| Scatter > Backscatter | `backscatter` | 0.1 | 0 to 0.5 | Float |
| Scatter > Alpha | `alpha` | 0.5 | slider 0 to 1, minimum 0 | Float |
| Scatter > Diameter | `diameter` | 20 | 0 to 50 | Float |
| Emission > Emission Coefficients | `emission_coeffs` | 0, 0, 0 |  | Vector |

## Cycles > Texture

### Cycles Brick Texture

Node type `cycles_brick_texture`. Outputs: Color, Fac.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Offset Amount | `offset` | 0.5 | 0 to 1 | Determines the brick offset of the various rows |
| Offset Frequency | `offset_frequency` | 2 | 1 to 99 | How often rows are offset. A value of 2 gives an even/uneven pattern of rows. |
| Squash Amount | `squash` | 1 | slider 0 to 10, minimum 0 | Factor to adjust the brick's width for particular rows determined by the Offset Frequency |
| Squash Frequency | `squash_frequency` | 2 | 1 to 99 | How often rows consist of "squished" bricks |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Color1 | `color1` | 0.8, 0.8, 0.8 |  | Color |
| Color2 | `color2` | 0.2, 0.2, 0.2 |  | Color |
| Mortar | `mortar` | 0, 0, 0 |  | Color |
| Scale | `scale` | 5 | slider 0 to 10 | Float |
| Mortar Size | `mortar_size` | 0.02 | 0 to 0.125 | Float |
| Mortar Smooth | `mortar_smooth` | 0.1 | 0 to 1 | Float |
| Bias | `bias` | 0 | -1 to 1 | Float |
| Brick Width | `brick_width` | 0.5 | slider 0.01 to 1, minimum 0.01 | Float |
| Row Height | `row_height` | 0.25 | slider 0.01 to 1, minimum 0.01 | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Checker Texture

Node type `cycles_checker_texture`. Outputs: Color, Fac.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Vector | `vector` | 0, 0, 0 |  | Point |
| Color1 | `color1` | 0.8, 0.8, 0.8 |  | Color |
| Color2 | `color2` | 0.2, 0.2, 0.2 |  | Color |
| Scale | `scale` | 5 | slider 0 to 10 | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Environment Texture

Node type `cycles_environment_texture`. Outputs: Color, Alpha.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Image | `filename` | (empty) |  | String |
| Color Space | `colorspace` | (empty) |  | String |
| Alpha | `alpha_type` | Auto | Unassociated, Auto, Associated, Ignore, Channel Packed | Menu |
| Interpolation | `interpolation` | Linear | Linear, Closest, Cubic, Smart | Texture interpolation |
| Projection | `projection` | Equirectangular | Equirectangular, Mirror Ball | Projection of the input image |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Missing | `missing` | 1, 0, 1 |  | Color |
| Missing Alpha | `missing_alpha` | 1 |  | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Gabor Texture

Node type `cycles_gabor_texture`. Outputs: Value, Phase, Intensity.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Type | `type` | 2D | 2D, 3D | The type of Gabor noise to evaluate |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Scale | `scale` | 5 | slider 0 to 10 | Float |
| Frequency | `frequency` | 2 | slider 0 to 10, minimum 0 | Float |
| Anisotropy | `anisotropy` | 1 | 0 to 1 | Float |
| Orientation | `orientation_2d` | 45 | slider 0 to 180 | Float, degrees |
| Orientation | `orientation_3d` | 1.41421, 1.41421, 0 |  | Vector |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Gradient Texture

Node type `cycles_gradient_texture`. Outputs: Color, Fac.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Gradient Type | `gradient_type` | Linear | Linear, Quadratic, Easing, Diagonal, Spherical, Quadratic Sphere, Radial | Style of the color blending |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles IES Texture

Node type `cycles_ies_light`. Outputs: Fac.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| IES File | `filename` | (empty) |  | String |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Strength | `strength` | 1 | slider 0 to 10, minimum 0 | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Image Texture

Node type `cycles_image_texture`. Outputs: Color, Alpha.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Image | `filename` | (empty) |  | String |
| Color Space | `colorspace` | (empty) |  | String |
| Alpha | `alpha_type` | Auto | Unassociated, Auto, Auto Scene Linear, Associated, Ignore, Channel Packed | Menu |
| Interpolation | `interpolation` | Linear | Linear, Closest, Cubic, Smart | Texture interpolation |
| Projection | `projection` | Flat | Flat, Box, Sphere, Tube | Method to project 2D image on object with a 3D texture vector |
| Projection Blend | `projection_blend` | 0 | 0 to 1 | For box projection, amount of blend to use between sides |
| Extension | `extension` | Repeat | Repeat, Extend, Clip, Mirror | How the image is extrapolated past its original bounds |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Missing | `missing` | 1, 0, 1 |  | Color |
| Missing Alpha | `missing_alpha` | 1 |  | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Magic Texture

Node type `cycles_magic_texture`. Outputs: Color, Fac.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Depth | `depth` | 2 | 0 to 10 | Level of detail in the added turbulent noise |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Scale | `scale` | 5 | slider 0 to 10 | Float |
| Distortion | `distortion` | 1 | slider 0 to 10 | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Noise Texture

Node type `cycles_noise_texture`. Outputs: Fac, Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Dimensions | `dimensions` | 3D | 1D, 2D, 3D, 4D | Number of dimensions to output noise for |
| Type | `type` | fBM | Multifractal, Ridged Multifractal, Hybrid Multifractal, fBM, Hetero Terrain | Type of the Noise texture |
| Normalize | `use_normalize` | On |  | Normalize outputs to 0.0 to 1.0 range |
| Vector | `vector` | 0, 0, 0 |  | Point |
| W | `w` | 0 | slider -1 to 1 | Float |
| Scale | `scale` | 5 | slider 0 to 10 | Float |
| Detail | `detail` | 2 | 0 to 15 | Float |
| Roughness | `roughness` | 0.5 | 0 to 1 | Float |
| Lacunarity | `lacunarity` | 2 | slider 0 to 10, minimum 0 | Float |
| Offset | `offset` | 0 | slider -1 to 1 | Float |
| Gain | `gain` | 1 | slider 0 to 10, minimum 0 | Float |
| Distortion | `distortion` | 0 | slider -1 to 1 | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Sky Texture

Node type `cycles_sky_texture`. Outputs: Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Sky Type | `sky_type` | Multiple Scattering | Single Scattering, Multiple Scattering, Preetham, Hosek / Wilkie | Which sky model should be used |
| Sun Disc | `sun_disc` | On |  | Include the sun itself in the output |
| Sun Size | `sun_size` | 0.545 | 0 to 90 | Size of sun disc |
| Sun Intensity | `sun_intensity` | 1 | slider 0 to 10, minimum 0 | Strength of Sun |
| Sun Elevation | `sun_elevation` | 15 | slider -90 to 90 | Sun angle from horizon |
| Sun Rotation | `sun_rotation` | 0 | slider 0 to 360 | Rotation of sun around zenith |
| Altitude | `altitude` | 100 | slider 0 to 1000, minimum 0 | Height from sea level |
| Air | `air_density` | 1 | slider 0 to 10, minimum 0 | Density of air molecules. 0 means no air, 1 means urban city air |
| Aerosols | `aerosol_density` | 1 | slider 0 to 10, minimum 0 | Density of dust, pollution and water droplets. 0 means no aerosols, 1 means urban city aerosols |
| Ozone | `ozone_density` | 1 | slider 0 to 10, minimum 0 | Density of ozone layer. 0 means no ozone, 1 means urban city ozone |
| Sun Direction | `sun_direction` | 0, 0, 1 |  | Direction from where the sun is shining |
| Turbidity | `turbidity` | 2.2 | 1 to 10 | Atmospheric turbidity |
| Ground Albedo | `ground_albedo` | 0.3 | 0 to 1 | Ground color that is subtly reflected in the sky |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Voronoi Texture

Node type `cycles_voronoi_texture`. Outputs: Distance, Color, Position, W, Radius.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Dimensions | `dimensions` | 3D | 1D, 2D, 3D, 4D | Number of dimensions to output noise for |
| Feature Output | `feature` | F1 | F1, F2, Smooth F1, Distance to Edge, N-Sphere Radius | The Voronoi feature that the node will compute |
| Distance Metric | `metric` | Euclidean | Euclidean, Manhattan, Chebychev, Minkowski | The distance metric used to compute the texture |
| Normalize | `use_normalize` | Off |  | Normalize output Distance to 0.0 to 1.0 range |
| Vector | `vector` | 0, 0, 0 |  | Point |
| W | `w` | 0 | slider -1 to 1 | Float |
| Scale | `scale` | 5 | slider 0 to 10 | Float |
| Detail | `detail` | 0 | 0 to 15 | Float |
| Roughness | `roughness` | 0.5 | 0 to 1 | Float |
| Lacunarity | `lacunarity` | 2 | slider 0 to 10, minimum 0 | Float |
| Smoothness | `smoothness` | 1 | 0 to 1 | Float |
| Exponent | `exponent` | 0.5 | 0 to 32 | Float |
| Randomness | `randomness` | 1 | 0 to 1 | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles Wave Texture

Node type `cycles_wave_texture`. Outputs: Color, Fac.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Wave Type | `wave_type` | Bands | Bands, Rings | Menu |
| Bands Direction | `bands_direction` | X | X, Y, Z, Diagonal | Menu |
| Rings Direction | `rings_direction` | X | X, Y, Z, Spherical | Menu |
| Wave Profile | `profile` | Sine | Sine, Saw, Triangle | Menu |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Scale | `scale` | 5 | slider 0 to 10 | Float |
| Distortion | `distortion` | 0 | slider -1 to 1 | Float |
| Detail | `detail` | 2 | 0 to 15 | Float |
| Detail Scale | `detail_scale` | 1 | slider 0 to 10 | Float |
| Detail Roughness | `detail_roughness` | 0.5 | 0 to 1 | Float |
| Phase Offset | `phase` | 0 | slider -1 to 1 | Float |
| Texture Mapping > Location | `tex_mapping_translation` | 0, 0, 0 |  | Point |
| Texture Mapping > Rotation | `tex_mapping_rotation` | 0, 0, 0 |  | Vector, degrees |
| Texture Mapping > Scale | `tex_mapping_scale` | 1, 1, 1 |  | Vector |
| Texture Mapping > Minimum | `tex_mapping_min` | -3.40282e+38, -3.40282e+38, -3.40282e+38 |  | Vector |
| Texture Mapping > Maximum | `tex_mapping_max` | 3.40282e+38, 3.40282e+38, 3.40282e+38 |  | Vector |
| Texture Mapping > Clamp | `tex_mapping_use_minmax` | Off |  | Boolean |
| Texture Mapping > X | `tex_mapping_x_mapping` | X | X, None, Z, Y | Menu |
| Texture Mapping > Y | `tex_mapping_y_mapping` | Y | X, None, Z, Y | Menu |
| Texture Mapping > Z | `tex_mapping_z_mapping` | Z | X, None, Z, Y | Menu |
| Texture Mapping > Vector Type | `tex_mapping_type` | Texture | Point, Texture, Vector, Normal | Menu |
| Texture Mapping > Projection | `tex_mapping_projection` | Flat | Flat, Sphere, Tube, Cube | Menu |

### Cycles White Noise Texture

Node type `cycles_white_noise_texture`. Outputs: Value, Color.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Dimensions | `dimensions` | 3D | 1D, 2D, 3D, 4D | Number of dimensions to output noise for |
| Vector | `vector` | 0, 0, 0 |  | Point |
| W | `w` | 0 | slider -1 to 1 | Float |

## Cycles > Utilities > Math

### Cycles Boolean Math

Node type `cycles_boolean_math`. Outputs: Boolean.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Operation | `math_type` | And | And, Or, Not, Not And, Nor, Equal, Not Equal, Imply, Subtract | Menu |
| Boolean | `boolean1` | 0 |  | Int |
| Boolean | `boolean2` | 0 |  | Int |

### Cycles Clamp

Node type `cycles_clamp`. Outputs: Result.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Clamp Type | `clamp_type` | Min Max | Min Max, Range | Menu |
| Value | `value` | 1 | slider 0 to 10 | Float |
| Min | `min` | 0 | slider -1 to 1 | Float |
| Max | `max` | 1 | slider 0 to 10 | Float |

### Cycles Float Curve

Node type `cycles_float_curve`. Outputs: Value.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Curve | `curve` | ramp |  | Float |
| Factor | `fac` | 1 | 0 to 1 | Float |
| Value | `value` | 1 | slider 0 to 10 | Float |
| Min X | `min_x` | 0 |  | Float |
| Max X | `max_x` | 1 |  | Float |
| Extrapolate | `extrapolate` | On |  | Boolean |

### Cycles Integer Math

Node type `cycles_integer_math`. Outputs: Value.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Operation | `math_type` | Add | Add, Subtract, Multiply, Divide, Multiply Add, Absolute, Negate, Power, Minimum, Maximum, Sign, Divide Round, Divide Floor, Divide Ceiling, Floored Modulo, Modulo, Greatest Common Divisor, Least Common Multiple | Menu |
| Value | `value1` | 0 | slider -1 to 1 | Int |
| Value | `value2` | 0 | slider -1 to 1 | Int |
| Value | `value3` | 0 | slider -1 to 1 | Int |

### Cycles Map Range

Node type `cycles_map_range`. Outputs: Result.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Interpolation Type | `range_type` | Linear | Linear, Stepped Linear, Smooth Step, Smoother Step | Menu |
| Clamp | `clamp` | On |  | Clamp the result to the target range [To Min, To Max] |
| Value | `value` | 1 | slider 0 to 10 | Float |
| From Min | `from_min` | 0 | slider -1 to 1 | Float |
| From Max | `from_max` | 1 | slider 0 to 10 | Float |
| To Min | `to_min` | 0 | slider -1 to 1 | Float |
| To Max | `to_max` | 1 | slider 0 to 10 | Float |
| Steps | `steps` | 4 | slider 0 to 10 | Float |

### Cycles Math

Node type `cycles_math`. Outputs: Value.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Operation | `math_type` | Add | Add, Subtract, Multiply, Divide, Multiply Add, Power, Logarithm, Square Root, Inverse Square Root, Absolute, Exponent, Minimum, Maximum, Less Than, Greater Than, Sign, Compare, Smooth Minimum, Smooth Maximum, Round, Floor, Ceil, Truncate, Fraction, Truncated Modulo, Floored Modulo, Wrap, Snap, Ping-Pong, Sine, Cosine, Tangent, Arcsine, Arccosine, Arctangent, Arctan2, Hyperbolic Sine, Hyperbolic Cosine, Hyperbolic Tangent, To Radians, To Degrees | Menu |
| Clamp | `use_clamp` | Off |  | Clamp result of the node to 0.0 to 1.0 range |
| Value | `value1` | 0.5 | slider 0 to 1 | Float |
| Value | `value2` | 0.5 | slider 0 to 1 | Float |
| Value | `value3` | 0.5 | slider 0 to 1 | Float |

### Cycles Mix

Node type `cycles_mix_float`. Outputs: Result.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Clamp Factor | `use_clamp` | On |  | Clamp the factor to [0,1] range |
| Factor | `fac` | 1 | 0 to 1 | Float |
| A | `a` | 0 | slider -1 to 1 | Float |
| B | `b` | 0 | slider -1 to 1 | Float |

## Cycles > Utilities > Vector

### Cycles Combine XYZ

Node type `cycles_combine_xyz`. Outputs: Vector.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| X | `x` | 0 | slider -1 to 1 | Float |
| Y | `y` | 0 | slider -1 to 1 | Float |
| Z | `z` | 0 | slider -1 to 1 | Float |

### Cycles Get Vector Component

Node type `cycles_get_vector_component`. Outputs: Value.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Vector | `vector` | 0, 0, 0 |  | Vector |
| Index | `index` | 0 | slider -1 to 1 | Int |

### Cycles Mapping

Node type `cycles_mapping`. Outputs: Vector.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Type | `mapping_type` | Point | Point, Texture, Vector, Normal | Type of vector that the mapping transforms |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Location | `location` | 0, 0, 0 |  | Point |
| Rotation | `rotation` | 0, 0, 0 |  | Point, degrees |
| Scale | `scale` | 1, 1, 1 |  | Point |

### Cycles Mix

Node type `cycles_mix_vector`. Outputs: Result.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Clamp Factor | `use_clamp` | On |  | Clamp the factor to [0,1] range |
| Factor | `fac` | 1 | 0 to 1 | Float |
| A | `a` | 0, 0, 0 |  | Vector |
| B | `b` | 0, 0, 0 |  | Vector |

### Cycles Mix

Node type `cycles_mix_vector_non_uniform`. Outputs: Result.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Clamp Factor | `use_clamp` | On |  | Clamp the factor to [0,1] range |
| Factor | `fac` | 0.5, 0.5, 0.5 |  | Vector |
| A | `a` | 0, 0, 0 |  | Vector |
| B | `b` | 0, 0, 0 |  | Vector |

### Cycles Normal

Node type `cycles_normal`. Outputs: Normal, Dot.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Normal | `normal` | 0, 0, 1 |  | Normal |
| Direction | `direction` | 0, 0, 0 |  | Vector |

### Cycles Radial Tiling

Node type `cycles_radial_tiling`. Outputs: Segment Coordinates, Segment ID, Segment Width, Segment Rotation.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Normalize | `use_normalize` | Off |  | Normalize the X coordinate of the Segment Coordinates output to a [0, 1] interval and offset the Y coordinate into a [0, infinity) interval. When checked, the textures are stretched to fit into each angular segment. When not checked, the parts of the textures that don't fit into each angular segment are cropped |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Sides | `r_gon_sides` | 5 | slider 2 to 10, minimum 2 | Float |
| Roundness | `r_gon_roundness` | 0 | 0 to 1 | Float |

### Cycles Separate XYZ

Node type `cycles_separate_xyz`. Outputs: X, Y, Z.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Vector | `vector` | 0, 0, 0 |  | Color |

### Cycles Set Normal

Node type `cycles_set_normal`. Outputs: Normal.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Direction | `direction` | 0, 0, 0 |  | Vector |

### Cycles Vector Curves

Node type `cycles_vector_curves`. Outputs: Vector.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| X | `curves_x` | ramp |  | Float |
| Y | `curves_y` | ramp |  | Float |
| Z | `curves_z` | ramp |  | Float |
| Factor | `fac` | 1 | 0 to 1 | Float |
| Vector | `value` | 0, 0, 0 |  | Vector |
| Min X | `min_x` | -1 |  | Float |
| Max X | `max_x` | 1 |  | Float |
| Extrapolate | `extrapolate` | On |  | Boolean |

### Cycles Map Range

Node type `cycles_vector_map_range`. Outputs: Vector.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Interpolation Type | `range_type` | Linear | Linear, Stepped Linear, Smooth Step, Smoother Step | Menu |
| Clamp | `use_clamp` | On |  | Clamp the result to the target range [To Min, To Max] |
| Vector | `vector` | 0, 0, 0 |  | Vector |
| From Min | `from_min` | 0, 0, 0 |  | Vector |
| From Max | `from_max` | 1, 1, 1 |  | Vector |
| To Min | `to_min` | 0, 0, 0 |  | Vector |
| To Max | `to_max` | 1, 1, 1 |  | Vector |
| Steps | `steps` | 4, 4, 4 |  | Vector |

### Cycles Vector Math

Node type `cycles_vector_math`. Outputs: Value, Vector.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Operation | `math_type` | Add | Add, Subtract, Multiply, Divide, Multiply Add, Cross Product, Project, Reflect, Refract, Faceforward, Dot Product, Distance, Length, Scale, Normalize, Absolute, Power, Sign, Minimum, Maximum, Round, Floor, Ceil, Fraction, Modulo, Wrap, Snap, Sine, Cosine, Tangent, Logarithm | Menu |
| Vector | `vector1` | 0, 0, 0 |  | Vector |
| Vector | `vector2` | 0, 0, 0 |  | Vector |
| Vector | `vector3` | 0, 0, 0 |  | Vector |
| Scale | `scale` | 1 | slider 0 to 10 | Float |

### Cycles Vector Rotate

Node type `cycles_vector_rotate`. Outputs: Vector.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Type | `rotate_type` | Axis Angle | Axis Angle, X Axis, Y Axis, Z Axis, Euler | Type of angle input |
| Invert | `invert` | Off |  | Invert the rotation angle |
| Vector | `vector` | 0, 0, 0 |  | Vector |
| Center | `center` | 0, 0, 0 |  | Point |
| Axis | `axis` | 0, 0, 1 |  | Vector |
| Angle | `angle` | 0 | slider -180 to 180 | Float, degrees |
| Rotation | `rotation` | 0, 0, 0 |  | Point, degrees |

### Cycles Vector Transform

Node type `cycles_vector_transform`. Outputs: Vector.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Type | `transform_type` | Vector | Point, Vector, Normal | Menu |
| Convert From | `convert_from` | World | World, Object, Camera | Space to convert from |
| Convert To | `convert_to` | Object | World, Object, Camera | Space to convert to |
| Vector | `vector` | 0.5, 0.5, 0.5 |  | Vector |

## Cycles > Vector

### Cycles Parallax Occlusion

Node type `cycles_parallax_occlusion`. Outputs: Vector.

| Input | Parameter | Default | Range or choices | Description |
|---|---|---|---|---|
| Height | `height` | 1 |  | Float |
| Vector | `vector` | 0, 0, 0 |  | Point |
| Depth | `depth` | 0.05 |  | Float |
| Steps | `steps` | 16 | 1 to 64 | Int |
| UV Map | `uv_map` | (empty) |  | String |
