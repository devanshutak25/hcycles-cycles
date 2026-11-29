# Objects and geometry

This page covers how USD geometry reaches Cycles: per-object Cycles settings, primvars that
shaders can read, instancing, implicit shapes, curves, points and subdivision.

## Supported geometry

| USD prim | Cycles geometry |
|---|---|
| Mesh | Triangle mesh, with optional subdivision; face sets (geometry subsets) with their own materials. Normals: vertex and face-varying normals are used, uniform (per face) normals shade the faces flat, without normals the mesh is smooth. Subdivision scheme meshes (catmullClark, loop) ignore authored normals when they are refined, and use them at refine level 0 (e.g. husk `--complexity low`), like Karma |
| BasisCurves | Curves (hair), rendered as ribbons or 3D curves |
| Points | Spheres, one per point, sized by `widths` |
| ParticleField3DGaussianSplat | Gaussian splats (see [Gaussian splats](#gaussian-splats)) |
| Volume | Volume (see [volumes.md](volumes.md)) |
| Sphere, Cube, Cone, Cylinder, Capsule, Plane | Implicit shapes, converted to meshes |
| TetMesh | A mesh of its surface triangles (*untested*) |
| NurbsCurves, NurbsPatch | Curves and meshes approximating the NURBS, made by Hydra like for Houdini GL (Storm) (*untested*) |
| PointInstancer, native instances | Cycles instances |

Cycles renders the default and render purposes by default (proxy and guide prims are left out);
the viewport's purpose toggles change which purposes are drawn, also while rendering. USD
visibility (`invisible`) hides a prim.

## Per-object settings

The **Render Geometry Settings LOP** gets a **Cycles** tab with Blender's object visibility and
shading options. The settings are authored as constant primvars named
`primvars:cycles:object:<setting>`. Like any constant primvar they are inherited, so you can set
them on a parent prim to affect everything below it. Settings that are not authored use their
defaults (shown below), and removing a setting returns the object to its default.

The tables are generated from the same layout as the UI.

### Relations

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Pass Index | `primvars:cycles:object:pass_id` | 0 | Index number for the Object Index pass (`IndexOB`) and the Object Index output of the Object Info node, like Blender's object Pass Index |

### Motion Blur

The **Motion Blur** toggle in the panel header turns the panel on; the other settings only apply
when it is on. See [motion-blur.md](motion-blur.md#transform-and-deformation-samples) for how the
sample settings work together.

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Motion Blur | `primvars:cycles:object:use_motion_blur` | On | Use motion blur for this object, when the Motion Blur render setting is on. Off, the object renders sharp at the shutter center and has no motion vectors |
| Steps | `primvars:cycles:object:motion_steps` | 0 | Motion steps of this object: 2^steps + 1 motion samples over the shutter, for curved motion. 0 uses the Motion Steps render setting |
| Transform Samples | `primvars:cycles:object:transform_samples` | 0 | Number of samples of the transform over the shutter, like Karma's Transform Time Samples. 1 is no transform blur, 0 uses the motion steps. Even numbers are rounded up to the next odd one, so that one sample is at the frame. *Untested* |
| Deformation Samples | `primvars:cycles:object:deform_samples` | 0 | Number of samples of the points over the shutter, like Karma's Geometry Time Samples. 1 is no deformation blur, 0 uses the motion steps. *Untested* |
| Samples from Stage | `primvars:cycles:object:samples_from_stage` | Off | Take the number of transform and deformation samples from the time samples of the stage inside the shutter, like Karma's Motion Samples from Stage. Off by default, unlike in Karma, so existing scenes keep their motion steps. *Untested* |

### Visibility > Ray Visibility

Turning off a ray type hides the object from that kind of ray, like Blender's object Ray
Visibility panel. For example, turn off **Camera** to hide an object from the camera while it still
casts shadows and shows in reflections.

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Camera | `primvars:cycles:object:visible_camera` | On | Object visibility for camera rays |
| Diffuse | `primvars:cycles:object:visible_diffuse` | On | Object visibility for diffuse reflection rays |
| Glossy | `primvars:cycles:object:visible_glossy` | On | Object visibility for glossy reflection rays |
| Transmission | `primvars:cycles:object:visible_transmission` | On | Object visibility for transmission rays |
| Volume Scatter | `primvars:cycles:object:visible_volume_scatter` | On | Object visibility for volume scatter rays |
| Shadow | `primvars:cycles:object:visible_shadow` | On | Object visibility for shadow rays (off: the object casts no shadows) |
| Raycast | `primvars:cycles:object:visible_raycast` | On | Object visibility for the rays of Raycast shader nodes |

Karma's **Render Visibility** (`primvars:karma:object:rendervisibility`, Karma tab of the Render
Geometry Settings LOP) also works, for the ray types without a Cycles setting: `primary` is
Camera, `shadow` Shadow, `diffuse` Diffuse, `reflect` Glossy, `refract` Transmission and `volume`
Volume Scatter, with Karma's patterns (`*`, `-shadow`, `primary|shadow`,
`-diffuse&-reflect&-refract&-volume&-sss`). Houdini's SOP Import sets `-shadow` on Gaussian splats.

### Visibility > Mask

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Shadow Catcher | `primvars:cycles:object:is_shadow_catcher` | Off | Only render shadows and reflections on this object, for compositing renders into real footage. Render the Shadow Catcher pass to get the shadows as a separate image (see [aovs.md](aovs.md)) |
| Holdout | `primvars:cycles:object:use_holdout` | Off | Render a hole in the image with transparent alpha instead of the object |

Karma's **Holdout Mode** (`primvars:karma:object:holdoutmode`) also works when these are not set:
Matte makes the object a Holdout, Background a Shadow Catcher.

### Visibility > Culling

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Use Camera Cull | `primvars:cycles:object:use_camera_cull` | Off | Allow this object and its instances to be culled by Simplify's Camera Culling (final renders) |
| Use Distance Cull | `primvars:cycles:object:use_distance_cull` | Off | Allow this object and its instances to be culled by Simplify's Distance Culling (final renders) |

Each instance of a point instancer is tested on its own bounding box. Per-instance values of
native instances are not read (the instanceable prim's value applies). Lights are never culled.

### Visibility > Caustics

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Cast Shadow Caustics | `primvars:cycles:object:is_caustics_caster` | Off | With Manifold Next Event Estimation, cast shadow caustics from refractive surfaces onto caustics receivers |
| Receive Shadow Caustics | `primvars:cycles:object:is_caustics_receiver` | Off | With Manifold Next Event Estimation, receive shadow caustics from caustics casters |

Shadow caustics also need **Shadow Caustics** on the light (see [lights.md](lights.md)).

### Visibility > Fast GI Approximation

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| AO Distance | `primvars:cycles:object:ao_distance` | 0 | AO distance used for the Fast GI approximation (0 uses the setting of the render settings) |

### Shading > Shadow Terminator

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Geometry Offset | `primvars:cycles:object:shadow_terminator_geometry_offset` | 0.1 | Offset rays from the surface to reduce shadow terminator artifacts on low poly geometry. Only affects triangles at grazing angles to the light |
| Shading Offset | `primvars:cycles:object:shadow_terminator_shading_offset` | 0 | Push the shadow terminator towards the light to hide artifacts on low poly geometry |

### Shading > Light Group

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Light Group | `primvars:cycles:object:lightgroup` | (empty) | Light group the object's emission belongs to. Render it with a light group pass on the Cycles Render Settings LOP, see [aovs.md](aovs.md#light-groups) |

### Subdivision

The **Adaptive Subdivision** toggle in the panel header turns the panel on. See
[Subdivision](#subdivision-1) below.

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Adaptive Subdivision | `primvars:cycles:object:use_adaptive_subdivision` | Off | Subdivide subdivision surfaces to the dicing rate of the render settings in pixels of the render camera, up to Max Subdivisions, also without a refinement level. Polygon meshes (`subdivisionScheme` `none`) are diced flat (bilinear). Off, they are subdivided up to their refinement level |
| Dicing Scale | `primvars:cycles:object:dicing_rate` | 1 | Multiplier for the dicing rate of the render settings |

### Volume

| Setting | USD attribute | Default | Description |
|---|---|---|---|
| Step Size | `primvars:cycles:object:volume_step_size` | 0 | Distance between volume samples in the volume's Space, with Biased volume rendering. 0 computes it from the voxel size. See [volumes.md](volumes.md#volume-settings) |
| Space | `primvars:cycles:object:volume_space` | Object | Space of the Step Size and density, like Blender's volume Space: Object (`object`, the USD convention) scales them with the object's transform, World (`world`) keeps them in world units |
| Clipping | `primvars:cycles:object:volume_clipping` | 0.001 | Voxels below this value are empty space, like Blender's volume Clipping |
| Precision | `primvars:cycles:object:volume_precision` | Half | Precision of the scalar fields in memory, like Blender's volume Precision: Full (`full`), Half (`half`) or Variable (`variable`). See [volumes.md](volumes.md#volume-settings) |
| Velocity Scale | `primvars:cycles:object:volume_velocity_scale` | 1 | Factor of the motion blur from the velocity field, like Blender's volume Velocity Scale. 0 turns it off. See [volumes.md](volumes.md#motion-blur) |
| Velocity Unit | `primvars:cycles:object:volume_velocity_unit` | Second | Unit of the velocity field, like Blender's volume Velocity Unit: Second (`second`) or Frame (`frame`). See [volumes.md](volumes.md#motion-blur) |

**Instances:** a setting authored on an instanceable prim (or a parent of it) applies to the
geometry of that native instance, for example a Light Group or Holdout set with a Render Geometry
Settings LOP on an instanced asset. UsdImaging moves such settings onto the instancer, and the
delegate applies them per instance where the prototype has no setting of its own (the
prototype's value wins, like for shader primvars). This was checked for native instances;
per-point `primvars:cycles:object:*` primvars of point instancers take the same path but are
*untested*, as are nested instancers.

### Karma object settings

Karma's settings on the Render Geometry Settings LOP (its Karma tab) are read while the Cycles
setting of the same object is not authored:

| Karma setting | USD attribute | Cycles setting |
|---|---|---|
| Render Visibility | `primvars:karma:object:rendervisibility` | Ray Visibility (above) |
| Holdout Mode | `primvars:karma:object:holdoutmode` | Holdout (Matte) or Shadow Catcher (Background) |
| Dielectric Priority | `primvars:karma:object:dielectricpriority` | Nested dielectric priority of the object (`primvars:cycles:object:dielectric_priority`), see [materials.md](materials.md#nested-dielectrics). *Untested* |
| Enable Motion Blur | `primvars:karma:object:mblur` | Motion Blur. *Untested* |
| Dicing Quality | `primvars:karma:object:dicingquality` | Dicing Scale (inverse: quality 2 dices twice as finely; approximate). *Untested* |
| Transform Time Samples, Geometry Time Samples, Motion Samples from Stage | `primvars:karma:object:xformsamples`, `geosamples`, `samplesfromstage` | Transform Samples, Deformation Samples, Samples from Stage. *Untested* |
| Velocity Blur, Instance Velocity Blur | `primvars:karma:object:vblur`, `instance_vblur` | How velocities blur, see [motion-blur.md](motion-blur.md#velocity-blur-modes). *Untested* |
| Instance Time Samples | `primvars:karma:object:instance_samples` (on a point instancer) | Motion samples of the instances. *Untested* |

Karma's Linear Blur motion style has no Cycles equivalent: Cycles always blurs transforms with
rotation.

## Primvars in shaders

Every USD primvar can be read in a shader by name. This works with the Cycles **Attribute**,
**UV Map**, **Color Attribute**, **Normal Map** and **Tangent** nodes, the USD Primvar Reader,
MaterialX geometry nodes (`geompropvalue`, `texcoord`, `geomcolor`) and OSL `getattribute()`.

- **All interpolations** work on meshes (also subdivided), curves and points: constant, uniform,
  varying, vertex and face-varying. Volumes support constant primvars.
- **Types:** float, double, half, int and bool scalars, 2, 3 and 4 component vectors and colors,
  and arrays (with `elementSize`). Matrix, string and int64 primvars are not exported.
- **Houdini names work:** `Cd`, `Alpha`, `uv`, `v` and `accel` find `displayColor`,
  `displayOpacity`, `st`, `velocities` and `accelerations`, and the other way round. A shader can
  also ask for `primvars:<name>`.
- **UV maps:** `st` (or `uv`, or the first primvar with the texture coordinate role) is the default
  UV map, which the UV Map node, image textures and normal mapping use. Other UV sets are read by
  name.
- **Colors:** `displayColor` (or `Cd`) is the color attribute at every interpolation, which the
  Color Attribute node reads. A constant color also sets the Object Info node's Color, and a
  constant `displayOpacity` its Alpha (1 without one, like Blender's object color).
- **Normals:** face-varying normals (Houdini vertex normals `N`) are used as corner normals, so
  hard edges render as authored.
- Only primvars that a shader reads are sent to Cycles, so unused primvars cost no memory. When an
  edited material starts reading a new primvar, the geometry is updated without a restart.

The **Primvar AOV** feature writes primvars to images without changing the materials, see
[aovs.md](aovs.md#primvar-aov).

## Instancing

Point instancers (from the Instancer LOP, or SOP Import of packed primitives) and native USD
instances render as Cycles instances, which share their geometry in memory. Nested point
instancers work, and the instances' orientation (`orientations`), scale (`scales`) and position
are applied in USD's order.

**Instance primvars:** per-point primvars of a point instancer, and constant primvars on native
instances, reach the shaders of the prototypes as attributes. When a primvar exists at several
levels, the prototype's own primvar wins, then the innermost instancer, like in Karma. A
per-instance `displayColor` (or `Cd`) also gives each instance its Object Info color.

Instance primvars are stored only for the names that shaders read.

## Implicit shapes

USD's implicit shapes (Sphere, Cube, Cone, Cylinder, Capsule and Plane) are converted to meshes:

- Spheres, cylinders, cones and capsules are smooth meshes with 64 segments and normals; a sphere
  of radius 1 matches the analytic size within 0.2%.
- The Cube has flat shaded faces.
- All shapes get texture coordinates (`st`) laid out like Blender's primitives: the sphere like a
  UV sphere, revolved shapes around their axis with planar caps, the cube in a cross layout. An
  authored UV primvar wins.

## Curves

Curves render in one of two shapes, chosen for the whole scene with Render Settings > Curves >
**Shape** (`cycles:curve_shape`):

| Shape | Use |
|---|---|
| Rounded Ribbons (default) | Flat ribbons facing the camera with rounded normals. Fast, good for hair seen from a distance |
| 3D Curves | Round tubes. Accurate for close-ups and when hair is seen from different angles |

Changing the shape restarts the render. The Blender Defaults button of the Cycles Render Settings
LOP sets 3D Curves.

Curve width comes from `widths` (constant, uniform, varying or vertex). Every USD curve type
renders with its own shape: linear curves as Cycles' linear 3D curves (with the 3D Curves shape),
cubic Bezier, B-spline and Catmull-Rom curves converted to Cycles' Catmull-Rom keys (Bezier curves
sampled 3 times per segment, B-splines twice), periodic curves closed and pinned curves through
their end points. Primvars follow the conversion. Use the **Curves Info** node (`hair_info`) and the hair BSDFs (**Principled Hair BSDF**,
**Hair BSDF**) for hair shading.

## Points

Points render as spheres with the radius `widths / 2`. All primvar interpolations work on points.

**Point lifetime:** with motion blur on, points and Gaussian splats with the primvars `age` and
`life` (seconds, as SOP Import writes Houdini's `age` and `life` point attributes) are born and die
within the shutter: a point exists from `-age` to `life - age` seconds after the frame, so a point
born or dying during the shutter is partly transparent, and its shadow too. Per point or constant
values, any float type. A `life` of 0 or less (or a value that is not finite) means no lifetime:
the point is always there. The lifetime follows the shutter and the Deformation Samples of the
object, with the frame rate of the scene; with motion blur off (or Deformation Samples 1), when a
primvar is missing or its size does not match, or when every point lives over the whole shutter,
nothing changes and nothing is added. Houdini's `dead` attribute is not read, and points whose ids
appear or disappear between time samples are not clipped (*untested*).

## Gaussian splats

`ParticleField3DGaussianSplat` prims (Houdini's SOP Import writes them for splats from the Bake
Gaussian Splats SOP or a PLY file) render as Cycles Gaussian splats: `positions`, `orientations`,
`scales` and `opacities` (float or half) and the spherical harmonics coefficients
(`radiance:sphericalHarmonicsCoefficients`, degree 0 to 3; higher degrees are cut at 3). Without
coefficients a splat has its `displayColor` (the Bake Gaussian Splats SOP writes only that unless
Compute SPH Coefficients is on), in scene linear like Karma reads it, else it is mid grey (USD's DC
signal of 0.5). Cycles stores the degree 1 to 3
coefficients in 8 bits, clamped to [-1, 1]. Splats without a material use Cycles' default splat
shader (the splat's view-dependent radiance as emission); a bound material replaces it.

Flat splats (2DGS style, a scale down to about 1e-9) keep their full opacity. Each splat is cut
where its response falls below 1/255, like 3DGS (Cycles' own cut is 0.01). Scans are often
captured close to the camera: give the camera a near clipping range below 1 (USD's default
`clippingRange` is 1 to 1e6), or the splats nearer than 1 are cut away.

With motion blur, animated splat positions blur, and so do animated scales, orientations and
opacities (time samples, like in Karma; *untested*). They follow the Deformation Samples of the
object. The spherical harmonics are taken at the frame. Splats with `age` and `life` primvars
are born and die within the shutter like [points](#points).

## Subdivision

Meshes with the `subdivisionScheme` `catmullClark` (or `bilinear`) are subdivided by Cycles. Creases,
corners and boundary interpolation rules are passed to Cycles. Cycles dices the surface into
micropolygons of a size in pixels of the camera you render through, or of the render settings'
**Dicing Camera** when it is set.

- **Without Adaptive Subdivision** (default), a mesh is subdivided when Hydra passes a refine level
  above 0 (Houdini's level of detail; `husk` passes one), up to that many levels, with micropolygons
  of 1 pixel. Otherwise it renders as its control mesh.
- **With Adaptive Subdivision** (Render Geometry Settings LOP, Cycles tab, Subdivision panel), the
  mesh is always subdivided, up to **Max Subdivisions** levels, with micropolygons of the
  **Dicing Rate** of the render settings (Render or Viewport) times the object's **Dicing Scale**.
  Geometry outside the camera view is diced more coarsely by **Offscreen Scale**. This is Blender's
  adaptive subdivision: detail where the camera sees it, for displacement-heavy assets. Polygon
  meshes (`subdivisionScheme` `none`, the SOP Import default unless **Import Polygons as
  Subdivision** is on) are diced too, with flat (bilinear) subdivision that keeps their shape,
  like Blender's Simple subdivision.

The dicing settings are in the render settings' **Subdivision** panel (see
[render-settings.md](render-settings.md#subdivision)). Changing them dices the meshes again without
restarting the render.

For true displacement (material **Settings > Displacement**), the displaced detail is limited by
the mesh's resolution after subdivision, so use Adaptive Subdivision with a small dicing rate.

## Units

The scene renders in stage units (since Cycles 5.4 the delegate no longer scales it by the stage's
`metersPerUnit`), so Depth and Position passes are in stage units, like Karma's, and settings that
are distances (for example AO Distance, Mist Start and Depth, volume step sizes) are in stage units
too. Camera apertures and focal lengths are converted with `metersPerUnit`.
