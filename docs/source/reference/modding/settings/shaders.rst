Shaders Settings
################

.. omw-setting::
   :title: lighting upgrades
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Visual Upgrades`

   False draws lighting and tone the way the OpenGL entry does. It turns off ambient occlusion with its contact rays
   and specular occlusion, actor contact occlusion, specular antialiasing, physical falloff, interior fill,
   indirect light with its bounce, voxel trace, sun map, room maps and glow, surface relief, face normal
   correction, grass shading by height, and tone mapping with its glow. Lights use OpenGL's reach: 1.75 times
   their radius at a multiplier of 1, carried lights and spell projectiles reach no farther than other lights,
   and negative lights follow the multiplier.

   False takes precedence over the individual settings without changing them; true restores them.
   The in-game checkbox applies at once and prepares the shaders the new state needs before play continues.
   No effect on the OpenGL entry.

   With all five upgrade switches false, the Vulkan entries draw OpenGL's picture with simple water. The others
   are ``upgrades`` in :doc:`water`, :doc:`weather` and :doc:`shadows`, and ``particle upgrades`` below.
   Fixes for OpenGL's defects stay on, such as order-independent transparency, dissolving fades, distant paged
   lights and walls and floors that stop the interior sun. Negative lights take ambient light only.

.. omw-setting::
   :title: particle upgrades
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Visual Upgrades`

   False draws particles the way the OpenGL entry does: particles without normal maps take light by their
   facing, and flames cast no heat haze. The in-game checkbox applies at once. No effect on the OpenGL entry.

.. omw-setting::
   :title: force per pixel lighting
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Force the use of per-pixel lighting.
   By default, only bump- and normal-mapped objects use per-pixel lighting.
   Enabling per-pixel lighting results in visual differences to the original engine
   as certain lights in Morrowind rely on vertex lighting to look as intended.
   Note that groundcover shaders and particle effects ignore this setting.

.. omw-setting::
   :title: particle point lighting
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Allows particle systems to be lit by point lights. When disabled, particle systems will only be lit by the sun.
   This feature is enabled by default in Morrowind, but disabling it can increase performance in particle dense scenes.

.. omw-setting::
   :title: clamp lighting
   :type: boolean
   :range: true, false
   :default: false

   Cap lighting brightness at (1, 1, 1) to replicate Morrowind's rendering.
   Prevents overly bright or shifted colors but can dull lighting.

.. omw-setting::
   :title: location rendering profiles
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Enable profiles from ``location-rendering.yaml`` next to the active user
   ``openmw.cfg``. Profiles match exact interior cell names or the presence of
   qualifying attached negative lights in the current interior, and may
   temporarily override clamp lighting, forced per-pixel lighting, and automatic
   object normal/specular map discovery. The saved global shader settings are not
   rewritten.

   See :doc:`../location-rendering-profiles` for the profile format.

.. omw-setting::
   :title: auto use object normal maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Automatically detect and use object normal maps named with pattern defined by :ref:`normal map pattern`.
   Otherwise normal maps must be explicitly listed in mesh files.

.. omw-setting::
   :title: auto use object specular maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Automatically detect and use object specular maps named with pattern defined by :ref:`specular map pattern`.
   Only supported in `.osg` files.

.. omw-setting::
   :title: auto use terrain normal maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Same as :ref:`auto use object normal maps`, but applies to terrain.

.. omw-setting::
   :title: auto use terrain specular maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Use terrain specular maps if matching :ref:`terrain specular map pattern` texture exists.
   Texture RGB is layer color, alpha is specular multiplier.

.. omw-setting::
   :title: normal map pattern
   :type: string
   :default: _n

   Filename pattern used to detect normal maps automatically.

.. omw-setting::
   :title: normal height map pattern
   :type: string
   :default: _nh

   Alternative pattern for normal maps containing height in alpha channel for parallax effects.

.. omw-setting::
   :title: specular map pattern
   :type: string
   :default: _spec

   Filename pattern to detect object specular maps.

.. omw-setting::
   :title: terrain specular map pattern
   :type: string
   :default: _diffusespec

   Filename pattern to detect terrain specular maps.

.. omw-setting::
   :title: apply lighting to environment maps
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Enable lighting effects on environment map reflections to prevent glowing in dark areas.

.. omw-setting::
   :title: clustered lighting
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights` :bdg-success:`Launcher > Settings > Visuals > Lighting`

    Divides the screen into regions to assign lights, removing per-object light limits.

    Classic falloff and max light options do not apply in this mode.

    The Vulkan renderer entries light through clusters only.
    They turn this on whatever it is set to, and log one line when they do.

    Enables point light specular highlights on the water plane when the water shader is enabled.

   .. note::

      It is highly recommended to use this with per-pixel lighting enabled as vertex lighting can cause light pop at screen edges.

.. omw-setting::
   :title: light radius multiplier
   :type: float32
   :range: 1.0-100.0
   :default: 1.0
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Multiplier for point light radius. Larger values will increase the range of lights.
   It scales the renderer's own reach: 1.75 times a light's radius under OpenGL, 1.0 times under the Vulkan entries.
   The multiplier moves only where a light's pool ends: within three quarters of the radius the game data
   gives a light, a surface is lit the same at every value.
   Under the Vulkan entries negative lights, which darken what they reach, reach at most 1.75 times their
   radius at any value, so a larger multiplier never darkens a room.
   While ``lighting upgrades`` is false, Vulkan uses OpenGL's 1.75 reach and OpenGL's rules for carried,
   projectile and negative lights.

.. omw-setting::
   :title: carried light reach multiplier
   :type: float32
   :range: 1.0-8.0
   :default: 8.0

   Multiplies the radius of lights held by the player or NPCs, such as torches and lanterns,
   on top of ``light radius multiplier``.
   1.0 treats held lights like placed ones.
   The wider radius also widens the light's shadow reach.
   Near its carrier a held light is as bright as a placed one; farther out it fades more slowly and reaches farther.
   Its glow in the volumetric fog keeps the size and brightness a placed light of the same radius has,
   so a carrier seen from afar does not wear a large sphere of glow.
   No effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: ambient occlusion
   :type: boolean
   :range: true, false
   :default: true

   Darken the ambient light where a surface is hidden by what stands near it, under the Vulkan entries.
   A crate then meets the floor it stands on, a table has an underside and a corner is darker than the wall
   beside it.
   The occlusion is read from the depth of the frame, at half its resolution, and multiplies the ambient
   term alone: sunlight and lamp light keep their own brightness, and a surface lit without any ambient
   reads the same with this on or off.
   It costs 0.10 ms of GPU time at 1920x1080 on an RTX 4090, in a tomb and in a crowded arena alike, and
   0.04 ms on a Vivec exterior, because the pass is a fixed charge per pixel rather than per object.
   It has no effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: ambient occlusion strength
   :type: float32
   :range: 0.0-1.0
   :default: 0.8

   How much of the ambient light the occlusion may take away.
   Zero leaves the frame untouched and skips the work.
   It is a push constant of that pass, so moving it costs nothing and rebuilds no shader.
   Has no effect unless ``ambient occlusion`` is true.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: upgrade resolution divisor
   :type: int
   :range: 1, 2, 4
   :default: 2
   :location: :bdg-info:`In Game > Options > Visual Upgrades`

   Divides the resolution of the screen passes behind the upgrades.
   1 keeps each pass at its own resolution: local slot shadows at full resolution,
   ambient occlusion and world shadow shares at half, and bounce light at a quarter.
   2 halves the slot shadow pass. 4 takes slot shadows and world shadow shares to a quarter.
   Ambient occlusion stays at half and bounce light at a quarter.
   Each pass fills the full image again by depth, so edges keep their own surface.
   Vulkan only; the change applies on the next frame and rebuilds no shader.

.. omw-setting::
   :title: actor contact occlusion
   :type: boolean
   :range: true, false
   :default: true

   Also darken the ambient light under the actors nearest the camera, from three capsules fitted to each
   one's collision box, so an actor lit by ambient alone still meets the floor.
   It reaches the sixteen actors within 2048 units and fades a capsule in over a quarter of a second.
   An actor's own surface takes its occlusion from the screen-space pass instead, so no actor darkens itself.
   It costs 0.04 ms of GPU time at 1920x1080 on an RTX 4090 in an arena of four hundred actors, where the
   sixteen nearest fill the frame, and nothing above the noise in an ordinary room.
   Has no effect unless ``ambient occlusion`` is true, and none on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: specular antialiasing
   :type: boolean
   :range: true, false
   :default: true

   Widens a specular highlight where the surface normal changes within a pixel and lowers its peak to match,
   so the highlight keeps its total light but flickers less on glossy edges and distant water ripples.
   It follows Tokuyoshi and Kaplanyan's filtering of the normal distribution (I3D 2019) in the object, terrain,
   groundcover and water shaders; objects take it only with ``force per pixel lighting``.
   Flat surfaces keep their highlight.
   It costs about 0.06 ms of GPU time at 2560x1440 on an RTX 4090 in Vivec.
   False compiles nothing. No effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: sky light
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   Gives the weather's ambient light a direction: surfaces facing up take more of it, leaning toward the sky's
   colour, and surfaces facing down take less, in the opposite hue, so under a blue sky they read as lit by warm
   light bounced off the ground.
   The split is linear in the surface normal, so opposite faces and the average over every direction keep
   vanilla's ambient colour and brightness; walls facing sideways keep it exactly.
   At 1 the ambient from straight above is 20 percent brighter and a quarter of the way to the sky's hue.
   Zero leaves the frame untouched and compiles nothing. Interiors keep their look. No effect on the OpenGL entry.
   Has no effect while ``upgrades`` in ``Weather`` is false.

.. omw-setting::
   :title: backlit foliage
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   How much sunlight leaves and grass pass toward the eye when the sun stands behind them.
   The glow narrows around the sun, takes the leaf's own colour, and fades wherever the leaf is in shadow or under a
   cloud; with the sun in front it adds nothing. At 1 a leaf seen straight toward the sun gains half the sunlight.
   Foliage is groundcover, and the blended or alpha-tested parts of meshes whose file name contains ``flora``;
   trunks, hair, fences and banners keep vanilla's light.
   Point lights behind a leaf pass through it too, indoors as well: only toward the eye, narrowing around the light,
   and shaded by the leaves between the leaf and the light.
   Zero leaves the frame untouched and compiles nothing. No effect on the OpenGL entry.
   Has no effect while ``upgrades`` in ``Weather`` is false.

.. omw-setting::
   :title: sky visibility
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   Under a clouded sky all the ambient light comes from the sky, so this dims the ambient where the terrain hides
   it: valley floors, the foot of a slope, under a ridge. It reads the horizon ``distant terrain shadows`` keeps per
   direction and takes the share a level surface sees, the mean of the squared cosine of the horizon toward the
   west, the south and the east; objects lifted above the ground see past near ridges.
   It scales with the square of the weather's cloud cover: overcast and storms take all of it, cloudy skies about
   half, and clear skies none at 1, where a sixteenth would not show and the reads are skipped. Short-range occlusion under eaves and against walls stays with ``ambient occlusion``.
   Needs ``distant terrain shadows``. Zero leaves the frame untouched and compiles nothing. Interiors keep their
   look. No effect on the OpenGL entry.
   Has no effect while ``upgrades`` in ``Weather`` is false.

.. omw-setting::
   :title: classic falloff
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Use traditional point light attenuation without early fade out.
   Reduces lighting seams but may darken the scene.

   .. note::

      On the OpenGL entry this setting is only applicable when clustered lighting is disabled.
      The Vulkan entries ignore it and log one line when it is enabled.

.. omw-setting::
   :title: match sunlight to sun
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Aligns the sun light source direction with the visible sun position for realism.

.. omw-setting::
   :title: maximum light distance
   :type: float32
   :range: full float range
   :default: 8192
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Maximum distance at which lights illuminate objects.
   Set to ≤ 0 to disable fading for lights.
   Under the Vulkan entries, 0 lets distant lights shade out to the viewing distance.
   Every other value is a distance, so at the default lights fade out within one cell.

.. omw-setting::
   :title: light fade start
   :type: float32
   :range: 0.0-1.0
   :default: 0.85
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Fraction of max distance where light fading begins.

.. omw-setting::
   :title: max lights
   :type: int
   :range: 2-64
   :default: 16
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Maximum lights affecting each object.

   .. note::

      This setting is only applicable when clustered lighting is disabled

.. omw-setting::
   :title: minimum interior brightness
   :type: float32
   :range: 0.0-1.0
   :default: 0.08
   :location: :bdg-info:`In Game > Settings > Options > Video > Lights`

   Minimum ambient brightness inside interiors.
   Should be small to avoid unwanted visual changes.

.. omw-setting::
   :title: interior fill
   :type: float32
   :range: 0.0-2.0
   :default: 1.35
   :location: :bdg-info:`In Game > Options > Visual Upgrades > Lighting` :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Scales an interior cell's ambient light and its directional fill,
   after ``minimum interior brightness`` has raised them.
   Below 1.0 a room is lit more by its own lights, and at 0.0 by them alone.
   1.0 keeps the cell's lighting, and values above 1.0 brighten the room's shadows.
   It leaves light sources and exteriors unchanged. No effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: physical falloff
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Visual Upgrades > Lighting` :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Point lights fade with the inverse square of distance, capped near the light,
   and fade out smoothly toward their radius.
   With the default ``LightAttenuation`` fallback values and the default ``light radius multiplier``,
   a light is brighter near its source than on the OpenGL entry.
   A larger ``light radius multiplier`` extends the pool without brightening it near the light.
   Light adds up in display colour values, as on the OpenGL entry, not in linear light.
   It applies to every point light, indoors and out, and to their glow in the volumetric fog.
   No effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: physical falloff cap
   :type: float32
   :range: 1.0-8.0
   :default: 1.53

   The brightest a point light gets near its source with ``physical falloff``,
   as a multiple of the light's colour.
   Lower values dim the bright core around a lamp or flame and leave the rest of its pool unchanged.
   At 1.53 the core is no brighter than the pool at a third of the light's radius
   with the default ``light radius multiplier``.
   No effect without ``physical falloff`` or on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: indirect light
   :type: float32
   :range: 0.0-1.0
   :default: 0.5

   Each point light returns light from its surroundings. On discrete GPUs a light that casts world shadows
   returns it from the surfaces its shadow map sees, traced through a coarse grid of those surfaces, so
   furniture and walls in between block it. Overall it is about as bright as the share below.
   Other lights return a share of their level a third of their reach away, spread evenly across their reach
   and fading to zero at its edge, whatever the surface's direction or shadows. Ambient occlusion dims the
   returned light in corners. A light's shadow map keeps it out of rooms behind walls; lights without world
   shadows return light through walls.
   The light is gathered at a quarter of the screen's resolution from the opaque scene, so edges take light
   from what lies behind them. See-through surfaces take it only where they lie on an opaque surface.
   It works only with ``force per pixel lighting``. Zero compiles nothing. No effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: surface relief
   :type: float32
   :range: 0.0-4.0
   :default: 0.15
   :location: :bdg-info:`In Game > Options > Visual Upgrades > Lighting` :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Objects without a normal map take a height from their diffuse texture's brightness
   and bend their lighting normal by its slope, so light grazing a wall picks out cracks and ridges.
   Each unit of the value puts four game units of height between black and white.
   Objects with a normal map keep theirs; terrain and groundcover are unchanged.
   It takes two extra texture reads per pixel and works only with ``force per pixel lighting``.
   Zero compiles nothing. No effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: face normal correction
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Visual Upgrades > Lighting` :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Low-poly blocks often share one averaged normal at each corner, so a nearby light brightens one triangle of a face
   into a wedge along the quad's diagonal. Where an object's interpolated normal leans more than 15 degrees from its
   triangle, this setting bends it toward the triangle's plane, fully at 30 degrees. Normal maps, surface relief
   and specular filtering then start from the corrected normal. Only shapes built mostly from flat faces, with
   corner normals leaning 45 degrees or more from some of them, are bent, and only at corners where their faces meet
   at creases. Where two faces meet at less than 55 degrees, as round the sides of an octagonal pot, the normals stay
   smooth. A shape of one triangle counts as flat. Rocks, caves, actors and particles keep their normals, since their
   rounded look relies on the same averaging.
   It works only with ``force per pixel lighting``. False compiles nothing. No effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` is false.

.. omw-setting::
   :title: antialias alpha test
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Converts alpha testing to alpha-to-coverage for smoother edges with MSAA enabled.
   The Vulkan entries do not apply this setting.

.. omw-setting::
   :title: adjust coverage for alpha test
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Mitigates shrinking artifacts on alpha-tested textures without coverage-preserving mipmaps.

.. omw-setting::
   :title: soft particles
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Enables soft particles effect for smoother particle intersections.

.. omw-setting::
   :title: weather particle occlusion
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings > Visuals > Shaders`

   Prevents rain and snow clipping through ceilings by using an extra render pass.

   .. warning::

      Experimental and may cause visual oddities.
