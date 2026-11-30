Fog Settings
############

Aerial perspective and volumetric fog require ``upgrades = true`` in :doc:`weather`.
Weather upgrades leave the other fog settings unchanged.

.. omw-setting::
   :title: use distant fog
   :type: boolean
   :range: true, false
   :default: true
   
   This setting overhauls the behavior of fog calculations.

   Normally the fog start and end distance are proportional to the viewing distance
   and use the fog depth set in the fallback settings.

   Enabling this setting separates the fog distance from the viewing distance and fallback settings and makes fog distance
   and apparent density dependent on the weather and the current location according to the settings below.

   Unfortunately specific weather-dependent fog factor and offset parameters are currently hard-coded.
   They are based off the default settings of MGE XE.

   +--------------+------------+--------+
   | Weather Type | Fog Factor | Offset |
   +==============+============+========+
   | Clear        | 1.0        | 0.0    |
   +--------------+------------+--------+
   | Cloudy       | 0.9        | 0.0    |
   +--------------+------------+--------+
   | Foggy        | 0.2        | 0.3    |
   +--------------+------------+--------+
   | Overcast     | 0.7        | 0.0    |
   +--------------+------------+--------+
   | Rain         | 0.5        | 0.1    |
   +--------------+------------+--------+
   | Thunderstorm | 0.5        | 0.2    |
   +--------------+------------+--------+
   | Ashstorm     | 0.2        | 0.5    |
   +--------------+------------+--------+
   | Blight       | 0.2        | 0.6    |
   +--------------+------------+--------+
   | Snow         | 0.5        | 0.4    |
   +--------------+------------+--------+
   | Blizzard     | 0.16       | 0.7    |
   +--------------+------------+--------+

   Non-underwater fog start and end distance are calculated like this according to these parameters::

      fog start distance = fog factor * (base fog start distance - fog offset * base fog end distance)
      fog end distance = fog factor * (1.0 - fog offset) * base fog end distance

   Underwater fog distance is used as-is.

   A negative fog start distance means that the fog starts behind the camera
   so the entirety of the scene will be at least partially fogged.

   A negative fog end distance means that the fog ends behind the camera
   so the entirety of the scene will be completely submerged in the fog.

   Fog end distance should be larger than the fog start distance.

   This setting and all further settings can only be configured by editing the settings configuration file.

.. omw-setting::
   :title: distant land fog start
   :type: float32
   :range: full float32 range
   :default: 16384 (2 cells)
   

   This is the base fog start distance used for distant fog calculations in exterior locations.

.. omw-setting::
   :title: distant land fog end
   :type: float32
   :range: full float32 range
   :default: 40960 (5 cells)
   

   This is the base fog end distance used for distant fog calculations in exterior locations.

.. omw-setting::
   :title: distant underwater fog start
   :type: float32
   :range: full float32 range
   :default: -4096
   

   This is the base fog start distance used for distant fog calculations in underwater locations.

.. omw-setting::
   :title: distant underwater fog end
   :type: float32
   :range: full float32 range
   :default: 2457.6
   

   This is the base fog end distance used for distant fog calculations in underwater locations.

.. omw-setting::
   :title: distant interior fog start
   :type: float32
   :range: full float32 range
   :default: 0
   

   This is the base fog start distance used for distant fog calculations in interior locations.

.. omw-setting::
   :title: distant interior fog end
   :type: float32
   :range: full float32 range
   :default: 16384 (2 cells)
   

   This is the base fog end distance used for distant fog calculations in interior locations.

.. omw-setting::
   :title: radial fog
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-success:`Launcher > Settings > Visuals > Fog`

   Without it, the fog becomes thicker proportionally to your distance from the clipping plane set at the clipping distance, which causes distortion at the edges of the screen.
   This setting makes the fog use the actual eye point distance (or so called Euclidean distance) to calculate the fog, which makes the fog look less artificial, especially if you have a wide FOV.

.. omw-setting::
   :title: exponential fog
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-success:`Launcher > Settings > Visuals > Fog`

   Similar to "radial fog" but uses an exponential formula for the fog.

.. omw-setting::
   :title: sky blending
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-success:`Launcher > Settings > Visuals > Fog`

   Whether to use blending with the sky for everything that is close to the clipping plane.
   If enabled the clipping plane becomes invisible.

.. omw-setting::
   :title: sky blending start
   :type: float32
   :range: [0.0, 1.0)
   :default: 0.8
   :location: :bdg-success:`Launcher > Settings > Visuals > Fog`

   The fraction of the maximum distance at which blending with the sky starts.

.. omw-setting::
   :title: sky rtt resolution
   :type: float32|float32
   :default: 512 256

   The sky RTT texture size, used only for sky blending. Smaller values
   reduce quality of the sky blending, but can have slightly better performance.

.. omw-setting::
   :title: aerial perspective
   :type: boolean
   :range: true, false
   :default: true

   Haze from the air, under the Vulkan entries.
   Light from a surface fades with the length of air between it and the camera, from the first unit out. The
   air has a molecular part that thins over 8 km of height and an aerosol part that thins over 1.2 km, both
   relative to the water level, so low ground and water are in denser air than a ridge at the same distance.
   Distances count as perceived metres, 0.1 m per unit, so the island looks larger than its literal scale.
   Each weather sets the visibility of its air: 40 km in clear weather, 25 km when cloudy, 15 km when
   overcast and 10 km in the weathers that bring their own fog, rain, ash or snow.
   The weather's own fog is unchanged. Along each ray the denser of the air and the fog applies, so the two
   do not add up, and a surface at the fog end is hidden as it is with the setting off.
   The light the haze adds is the rendered sky in the same direction; for that the Vulkan entries render the
   sky target that ``sky blending`` uses, while sky blending's own fade is off unless that setting is on.
   Where the weather lets the sun through, the haze turns toward the sun's colour around it, without making
   a distant slope brighter than the sky behind it.
   Blue light fades from a distant surface first, so far land turns slightly warmer.
   It has no effect on the OpenGL entry, in an interior, or with the camera under water.

.. omw-setting::
   :title: aerial perspective strength
   :type: float32
   :range: 0.0-1.0
   :default: 1.0

   Scales the density of the air, the sun's colour in the haze and the split between the colour channels.
   At zero only the weather's own fog remains, in the colour of the sky behind it.
   Has no effect unless ``aerial perspective`` is true.

.. omw-setting::
   :title: volumetric fog
   :type: boolean
   :range: true, false
   :default: true

   Shade the near fog with the sun's shadow maps and light it with local lights, under the Vulkan entries.
   Every frame a small volume over the view is filled from the weather's own fog colour and density,
   the aerial perspective model, and summed front to back; lit surfaces and the sky then read the
   summed volume in place of the closed form, which continues past the volume's far slice (the
   weather's fog end, at most 8,192 units).
   Fog the sun reaches keeps the weather's fog colour. Fog behind a tree line or a ridge loses the
   sun's direct light, most of all when looking toward the sun, so the shaded columns and the lit shafts
   between crowns show most clearly against the light.
   Each cell averages the shadow over its neighbourhood, and the volume is smoothed before it is read,
   so thin branches cast soft shafts. Nothing is kept from one frame to the next.
   A weather record with little near fog shows little: vanilla's clear weather with ``use distant fog``
   on puts the fog start far beyond the volume.
   Lanterns, torches and other point lights scatter their own colour into the same fog, with the falloff
   they light surfaces with, so each wears a halo. The halo scatters in at least the weather's fog density,
   from the eye outward, and in more where the fog thickens. The fog between a light and the eye passes
   part of the halo and spreads the rest: a light deep in thick fog shows a dimmer core and a wider glow in
   its own colour, and a town hidden behind a ridge lights the fog above the ridge. A light near the eye,
   in the clear air before the fog, keeps a tight halo. A light that holds a world shadow cube is shadowed
   in the fog as on the ground, a fixture hides its part, and a light without a cube lights the fog through
   walls as it lights the walls. A light under the water surface does not light the fog.
   A halo fades out over the last quarter of the volume's depth, so a light that moves past the far
   slice loses its halo gradually.
   In interiors the volume carries only the local lights, with 15% of the glow they leave outdoors.
   On an RTX 4090 at 1920x1080 the three passes take about 0.24 ms of GPU time at high on a foggy night
   outdoors and about 0.21 ms in a tomb lit by fifty lights, plus the read in the main pass.
   Has no effect unless ``aerial perspective`` is true, or on the OpenGL entry. With the camera under
   water the volume carries only the sun shafts of ``underwater shafts`` in the ``Water`` section.

.. omw-setting::
   :title: volumetric fog quality
   :type: string
   :range: low, medium, high
   :default: medium

   The cells of the fog volume: 128 x 72 x 48 at low, 160 x 90 x 64 at medium, 192 x 108 x 96 at high,
   across the view and in depth.
   More cells draw finer shafts at more cost; the depth slices grow with distance from 64 units out,
   so the near field keeps its detail at every level.
   Has no effect unless ``volumetric fog`` is true.

.. omw-setting::
   :title: volumetric fog glow radius
   :type: float32
   :range: 0 to 4
   :default: 0.6

   The size of the glow local lights leave in the volumetric fog, as a multiple of the default.
   It scales both the halo's core, an eighth of the light's radius at 1, and the spread the fog in front adds.
   A larger value widens the glow and dims its centre; the total light it scatters stays within a few percent.
   Above 1 the spread samples a wider neighbourhood and costs more.
   Zero turns the glow off, and the volume then skips local lights.
   Has no effect unless ``volumetric fog`` is true.

.. omw-setting::
   :title: volumetric fog interior glow
   :type: float32
   :range: 0 to 1
   :default: 0.2

   The share of the local lights' glow that interior air keeps, so glows in rooms stay faint.
   At 1 interiors glow as much as exteriors; zero leaves interior air clear around lights.
   Has no effect unless ``volumetric fog`` is true, or on the OpenGL entry.

.. omw-setting::
   :title: first person carried glow
   :type: float32
   :range: 0 to 1
   :default: 0.1

   Scales the glow that the player's held light, such as a torch or a lantern, leaves in the volumetric fog
   while the camera is in first person.
   The light sits beside the eye, so its full glow covers most of the view.
   Zero hides the glow, and 1 keeps the glow every other light leaves.
   The light's lighting of surfaces does not change. In third person, and for lights other actors hold,
   the glow stays whole.
   Has no effect unless ``volumetric fog`` is true and ``volumetric fog glow radius`` is above zero.

.. omw-setting::
   :title: meshless light shadows
   :type: boolean
   :range: true, false
   :default: true

   Meshless point lights cast shadows into volumetric fog.
   Surface lighting and lights with meshes keep their shadows.
   Requires volumetric fog and local world shadows under Vulkan.

.. omw-setting::
   :title: volumetric fog height
   :type: float32
   :range: 0 to 4
   :default: 1

   How strongly the weather's fog thickens below the eye and thins above it.
   At the eye's height the fog keeps the weather's density. Below it the density grows by a factor of e every
   1,024 units at 1, and above it the density falls at the same rate, so valleys and water below the viewer hold
   more fog and hills above the viewer clear. The density is capped at four times the weather's. Clear air before
   the fog start keeps its density.
   Zero keeps the weather's fog uniform.
   Has no effect unless ``volumetric fog`` is true.

.. omw-setting::
   :title: volumetric fog wisps
   :type: float32
   :range: 0 to 4
   :default: 1

   How strongly slow, drifting structure varies the density of the weather's fog.
   Three bands of tiling noise, with features from about 4,000 units down to about 450, drift with the weather's
   wind, the finer bands faster. At 1 the density varies by up to 30 percent, and the average density matches the
   weather's. A band shows only where the volume's cells are small enough to resolve it, so the finer structure
   appears near the eye and does not flicker as the camera moves. Clear air before the fog start is not affected.
   Zero turns the wisps off.
   Has no effect unless ``volumetric fog`` is true.

.. omw-setting::
   :title: volumetric fog sky light
   :type: float32
   :range: 0 to 4
   :default: 1

   How much the weather's ambient sky light fills its fog where the sun does not reach.
   Where the weather's fog lies, the volume adds half the ambient light's luminance at 1, in the fog's colour, up to
   the fog colour itself: fog under clouds or behind terrain brightens toward the fog colour, fog the sun lights
   fully stays at it, and the fill dims at night. Clear air before the fog start receives none.
   Zero turns it off.
   Has no effect unless ``volumetric fog`` is true.

.. omw-setting::
   :title: volumetric fog storms
   :type: float32
   :range: 0 to 2
   :default: 1

   How strongly ash storms, blight storms and blizzards drive sheets of dust or snow through the weather's fog.
   In a storm the wisps reach full strength (the density varies by up to 90 percent at 1), stretch four times
   across the storm's wind into curtains, and move with the wind at 1,200 units a second, in the direction the
   storm's particles already blow. The fog in-scatters the weather's storm colour, the brown-grey of ash or the red
   of blight, and the sun shows as a pale disc through the dust. The storm's particles and sounds do not change.
   Zero reduces storms to the calm wisps.
   Has no effect unless ``volumetric fog`` is true.
