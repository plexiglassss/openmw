Shadows Settings
################

.. omw-setting::
   :title: upgrades
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Visual Upgrades`

   False draws shadows the way the OpenGL entry does: sun shadow maps only, with hard edges. It turns off local actor,
   night actor, light fixture and local world shadows, groundcover shadows, sun shadow softness and distant
   terrain and object shadows, and grass takes its sun shadow where it stands. Walls and floors still stop
   the interior sun.

   Local world shadow cubes keep rendering while modern lighting or weather reads them: indirect light uses
   them for its room maps, and volumetric fog keeps its glow from passing through walls. Only surfaces stop
   sampling them.

   False takes precedence over the individual settings without changing them; true restores them.
   The in-game checkbox applies at once and prepares the shaders the new state needs before play continues.
   No effect on the OpenGL entry.

.. omw-setting::
   :title: cloud shadows
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   How much the sky's own cloud layer shades the sunlight on the land, objects and volumetric fog.
   The shade is the cloud texture the sky draws, with its blend between weathers and its drift, projected
   along the sunlight from a height where its motion matches the sky's; one texture tile spans 16384 units.
   Each weather shades by its texture's mean cover, so clear skies leave faint wisps and cloudy skies patches.
   At 1 a sky fully covered by cloud takes 40 percent of the sunlight. It fades out as the sun sets.
   Zero leaves the frame untouched and compiles nothing. Interiors keep their look. No effect on the OpenGL entry.
   Has no effect while ``upgrades`` in ``Weather`` is false.

.. omw-setting::
   :title: enable shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable or disable shadow rendering using shadow mapping.
   More realistic but may reduce performance.
   Under the Vulkan entries, additive glows such as fire halos and candle flares cast no shadows.

.. omw-setting::
   :title: number of shadow maps
   :type: int
   :range: 1 to 8
   :default: 3

   Number of shadow maps used.
   More maps improve shadow quality but may reduce performance or cause texture conflicts.

.. omw-setting::
   :title: maximum shadow map distance
   :type: float32
   :range: full 32-bit float range
   :default: 8192
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Maximum distance shadows cover from the camera.
   Set ≤ 0 to disable distance limit.

.. omw-setting::
   :title: shadow fade start
   :type: float32
   :range: [0, 1]
   :default: 0.9

   Fraction of maximum shadow distance at which shadows start fading.
   No effect if distance limit disabled.

.. omw-setting::
   :title: enable debug hud
   :type: boolean
   :range: true, false
   :default: false

   Show debug HUD visualizing shadow map contents.
   Recommended for developers or advanced users.
   The Vulkan entries do not apply this setting.

.. omw-setting::
   :title: enable debug overlay
   :type: boolean
   :range: true, false
   :default: false

   Show debug overlay showing shadow map coverage areas.
   Recommended for advanced debugging.
   The Vulkan entries do not apply this setting.

.. omw-setting::
   :title: compute scene bounds
   :type: string
   :range: primitives | bounds | none
   :default: bounds
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Method to compute shadow map coverage:
   - `primitives`: better shadows, higher CPU cost
   - `bounds`: better performance, lower quality
   - `none`: disables computation

.. omw-setting::
   :title: shadow map resolution
   :type: int
   :range: dependent on GPU/driver
   :default: 1024
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Size of shadow maps.
   Higher values improve quality but increase GPU load.
   Powers of two may perform better on some hardware.

.. omw-setting::
   :title: actor shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows cast by NPCs and creatures.
   May reduce performance.

.. omw-setting::
   :title: player shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows cast by the player character.
   May reduce performance.

.. omw-setting::
   :title: terrain shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows cast by terrain.
   May reduce performance.

.. omw-setting::
   :title: object shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows cast by static objects.
   May reduce performance.

.. omw-setting::
   :title: enable indoor shadows
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-info:`In Game > Settings > Options > Video > Shadows`

   Enable shadows indoors.
   Only actors cast shadows indoors without full ceiling shadows.
   Can cause shadows appearing through objects.

.. omw-setting::
   :title: local actor shadows
   :type: boolean
   :range: true, false
   :default: true

   Cast actor shadows from nearby lamps, torches and fires, under the Vulkan entries.
   Each shadow darkens only the light that casts it, by what that light adds to the surface.
   A light that walls, floors or doors hide from an actor casts no shadow of that actor.
   ``enable indoor shadows`` turns these shadows on indoors, ``night actor shadows`` outdoors at night.
   The light the player carries casts them in every cell at any hour.
   An arm casts no shadow from the light it holds; the rest of the body does.
   Needs ``enable shadows`` and either ``actor shadows`` or ``player shadows``.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: night actor shadows
   :type: boolean
   :range: true, false
   :default: true

   Cast local actor shadows outdoors at night.
   Each actor takes its brightest light there; any further light is one another actor carries.
   Off, the player's carried light still casts them.
   The cascades stay on, so terrain and objects keep their moon shadows.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: indoor shadow casters
   :type: int32
   :range: 1 to 8
   :default: 6

   How many actors cast local shadows at once.
   The player comes first when ``player shadows`` is on, then the actors nearest the camera.
   Actors fade out near the distance of the first actor left out.
   Low-end value: 3.

.. omw-setting::
   :title: indoor shadow map size
   :type: int32
   :range: 128, 256, 512, 1024
   :default: 512

   Width and height in pixels of one actor's shadow map for one light.
   Low-end value: 256.

.. omw-setting::
   :title: indoor shadow lights per actor
   :type: int32
   :range: 1 to 2
   :default: 2

   How many nearby lights cast an actor's shadow under the Vulkan entries.
   Outdoors, lights after the first are those other actors carry.

.. omw-setting::
   :title: indoor shadow reach
   :type: float32
   :range: 1 to 4096
   :default: 4096

   Horizontal distance from an actor's feet at which its local shadows end.
   A shadow also ends at its light's radius, so the default leaves the light as the limit.
   Shadows fade over the last fifth of whichever distance applies.
   Low-end value: 320.

.. omw-setting::
   :title: indoor shadow floor margin
   :type: float32
   :range: 0 to 256
   :default: 32

   Height in world units that still counts as the floor an actor stands on.
   A surface this far below the feet takes the shadow as if at the feet, which keeps the shadow attached on uneven floors.
   Steps, rugs and rocks lower than the margin do not stop a shadow, and neither does a staircase that descends no steeper than one unit per two.
   There the shadow is cast on the actor's own floor plane and drops straight down onto the steps.
   Anything taller stops the shadow, and a floor overhead keeps the room below lit.

.. omw-setting::
   :title: indoor shadow occluder layers
   :type: boolean
   :range: true, false
   :default: true

   One layer records the nearest wall or floor behind each actor, as its light sees it, and the shadow stops there.
   Indoors the sun's cascades keep the same layer, so an actor upstairs casts no sun shadow into the room below.
   A receiver more than the floor margin behind that wall or floor keeps its sunlight.
   Furniture, containers and light fixtures do not stop a shadow, because they cast none of their own.
   False lets shadows pass through walls and floors and saves one pass per actor and light, and one per sun cascade indoors.

.. omw-setting::
   :title: indoor shadow extended reach
   :type: boolean
   :range: true, false
   :default: false

   Darken local shadows as if each casting light reached further, by the multiplier below.
   Lighting outside the shadows does not change.
   A shadow keeps three tenths of the surface's lighting, as light bouncing around a room would.

.. omw-setting::
   :title: indoor shadow reach multiplier
   :type: float32
   :range: 0 to 8
   :default: 2

   Light radius factor that ``indoor shadow extended reach`` applies.
   Values up to 1 change nothing.

.. omw-setting::
   :title: local shadow source radius
   :type: float32
   :range: >= 0
   :default: 8

   Radius in world units of a fixed light's source, such as a lantern, candle or brazier, under the Vulkan entries.
   It softens both the actor shadows the light casts and the world shadows of its cube.
   A larger source widens a shadow's edge with its distance from the caster.
   The shadow stays sharp where the caster touches the ground.
   A light without a mesh, such as the glow of luminous plants, casts its shadows from a larger source:
   this radius times the light's radius over 64, up to eight times this radius.
   World shadows from sources wider than 2 units take a wider filter that costs more. Opaque surfaces in the
   main view run it once per pixel at half resolution and smooth it along each surface; glass and
   other blended surfaces run it where they shade.
   Zero keeps hard edges at the lowest cost.

.. omw-setting::
   :title: carried light shadow source radius
   :type: float32
   :range: >= 0
   :default: 2

   The same radius for a light an actor carries, such as the player's torch or a guard's.
   A carried light burns close to its carrier, so a large value can fade the carrier's own shadow to a smudge.
   ``sun shadow softness`` sets the sun's penumbra on its own.

.. omw-setting::
   :title: light fixture shadows
   :type: boolean
   :range: true, false
   :default: true

   Let a fixture's model shade its own light, under the Vulkan entries.
   A brazier's bowl then darkens the floor around its stand, and a sconce darkens the wall below it.
   The shade fades out at four times the fixture's size, so rooms keep their lighting.
   Lights held by actors, and lanterns that enclose their light, stay open.
   So do campfires, whose separate logs each hide only a strip of the light.
   Struts and pipes outside a lamp's glass shade its light like any wall when ``local world shadows`` is true.
   Needs ``enable shadows``.
   While ``upgrades`` is false, surfaces ignore the cubes, but they keep rendering while
   ``indirect light`` in :doc:`shaders` or volumetric fog in :doc:`fog` is active and reads them.

.. omw-setting::
   :title: local shadow strength
   :type: float32
   :range: 0 to 1
   :default: 1

   Deepens the shadows of lamps, torches and fires, under the Vulkan entries.
   Where actor shadows, world shadows or a fixture take a share of a surface's point lighting,
   the point lighting left there loses that share again, times this value.
   At 1 a surface that keeps half of its point lighting keeps a quarter.
   A shadow from the light that dominates a spot then stays dark instead of filling with the other lights,
   while a faint light's shadow takes a small share and changes little.
   Zero lets each light darken only its own shadow.
   Needs ``force per pixel lighting``; objects lit per vertex, such as particles, keep zero.

.. omw-setting::
   :title: local world shadows
   :type: boolean
   :range: true, false
   :default: true

   Let walls, furniture and terrain shade the lights around them, under the Vulkan entries.
   A pillar beside a brazier then darkens the wall behind it, and a lantern stops at its own building.
   Actors keep their own shadows either way.
   Particles cast no world shadows; blended surfaces cast where their alpha exceeds one half.
   Each mapped light holds a cube of depth maps, redrawn only when a caster near it changes.
   With 256-pixel faces on an RTX 4090 at 1920x1080, eight mapped lights cost 0.24 ms of GPU time a frame
   in a tomb, 0.16 ms in a crowded city interior and 0.06 ms in a small room.
   Automatic selection maps 47 lights on that card. They add 0.13 ms in the tomb, whose 89 lights overlap,
   0.01 to 0.03 ms in the other scenes, and 74 MB of video memory.
   The CPU cost is the same or lower, because an actor lit by a mapped light needs no blocker map of its own.
   Needs ``enable shadows``.
   While ``upgrades`` is false, surfaces ignore the cubes, but they keep rendering while
   ``indirect light`` in :doc:`shaders` or volumetric fog in :doc:`fog` is active and reads them.

.. omw-setting::
   :title: local world shadow lights
   :type: int32
   :range: -1 to 63
   :default: -1

   How many lights hold a world shadow cube at once.
   The candidates are the lights of the loaded cells, whether or not they are in view,
   so turning the camera redraws nothing.
   When there are more candidates than cubes, the lights that contribute most at the camera win,
   and a light keeps its cube until a much stronger one arrives.
   A light that loses its cube crossfades with the light that takes it.
   A value of -1 sizes it from the graphics card: two lights for each GiB of its own memory, from 8 to 61.
   Integrated and software devices share the system's memory and get 8; an RTX 4090 gets 47.
   Each light costs six depth maps of ``local world shadow map size``, 6 MiB at 512 with 32-bit depth.
   An interior holds 20 to 30 lights; Balmora's loaded cells hold 53.
   Has no effect unless ``local world shadows`` is true.

.. omw-setting::
   :title: local world shadow map size
   :type: int32
   :range: 128, 256, 512, 1024
   :default: 512

   The size in pixels of one face of a world shadow cube.
   With 32-bit depth, one light at 512 takes 6 MiB: 47 lights take 282 MiB, and 63 lights at 1024 take 1512 MiB.
   Larger faces sharpen shadows near casters and use more memory.
   Below 1024, moving lights such as carried torches draw 1024 pixel faces in a second atlas.
   It holds one 25 MB cube per 4 GiB of the card's own memory, 1 to 4; integrated devices get 1.
   Has no effect unless ``local world shadows`` is true.

.. omw-setting::
   :title: local world shadow moving rate
   :type: int32
   :range: 0 to 60
   :default: 30

   How many times a second world shadows from moving objects redraw, such as swaying banners or a silt strider.
   A face such an object meets keeps a copy of its still casters' depth and redraws only the moving objects over it.
   An object with a light inside one of its moving parts, such as a brazier's turning orb, casts from that light as if
   still and never redraws it; every other light redraws the object as it moves.
   A part holds a light only when it is no wider than the light's reach, so a turning ring around a building holds
   none of the lamps inside.
   The copies take one face of ``local world shadow map size`` each, and only while something moves.
   They take at most a sixty-fourth of the graphics card's memory budget, from 32 to 512 MiB and at most 256 faces:
   an RTX 4090 keeps 88 faces at 1024 and 256 at 512.
   Integrated and software devices share the system's memory and leave moving objects out.
   A face without a copy keeps its still casters only.
   Each face keeps the rate on its own schedule, and faces are spread over frames:
   a frame redraws its share of the faces due plus one, and at most six; past that, faces wait and the rate drops.
   A rate above the frame rate redraws every frame.
   Zero leaves moving objects without world shadows until they hold still.
   Has no effect unless ``local world shadows`` is true.

.. omw-setting::
   :title: sun shadow softness
   :type: float32
   :range: [0, 4]
   :default: 2.0

   Width of the penumbra the sun's half-degree disc casts, as a multiple of the physical width.
   One gives the real width: about 2 cm under a caster 2 m up and 26 cm under one 30 m up.
   A shadow is then crisp where its caster is close and soft where the caster is far above.
   The penumbra stops widening above casters 30 m up and has the same width in world units in every
   cascade, so a shadow does not sharpen as the camera comes closer. Where the nearest cascade
   covers little ground, its filter stays within 5 percent of the map's side.
   Zero leaves the single hardware compare each cascade already does and compiles the search out.
   A change between nonzero values applies at once, without recompiling shaders.
   Vulkan entries only; the OpenGL entry ignores it.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: sun shadow weather
   :type: float32
   :range: [0, 2]
   :default: 1.0

   How far the weather widens the sun's penumbra and fades its shadow.
   Haze and thin cloud spread the sun's disc into a bright glow a few degrees across,
   so fog and cloud cover multiply the penumbra's width by up to 1 + 3 times this value.
   Widened penumbras stay within the clear-sky width under a 30 m caster, falling to two thirds of it
   at 2 in the haziest weather.
   Past about 85 percent cloud cover the cloud hides the sun's disc and scatters its light,
   so under overcast, rain and the storms the penumbra takes its full width
   and the sun's shadow fades to 60 percent of its strength at 1 and above.
   Below 1 the fade shrinks in proportion: 0.5 keeps 80 percent.
   Zero keeps ``sun shadow softness`` in every weather.
   Cloud cover is the mean alpha of the sky's cloud textures; haze is the weather's land fog depth.
   Applies at once; has no effect when ``sun shadow softness`` is zero.
   Vulkan entries only; the OpenGL entry ignores it.
   Has no effect while ``upgrades`` in ``Weather`` is false.

.. omw-setting::
   :title: groundcover shadows
   :type: boolean
   :range: true, false
   :default: true

   Let groundcover cast sun shadows, so each grass tuft shades the ground under itself.
   The shadows bend with the grass in the wind and where the player steps.
   Grass takes no shadow from anything within a tuft's height above it; it darkens toward its roots instead,
   which stays steady as it sways.
   A dense field draws its grass again into every cascade: on a West Gash field at 1080p
   that costs about 84 microseconds of cascade drawing and 63 of main pass on an RTX 4090.
   Turn it off to buy that time back on a weaker card.
   Vulkan entries only; the OpenGL entry ignores it.
   Has no effect unless ``terrain shadows`` or another caster class puts the cascades to work.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: distant terrain shadows
   :type: boolean
   :range: true, false
   :default: true

   Let ridges and mountains shade the land beyond ``maximum shadow map distance``.
   Background threads compute, once per cell, how high the terrain rises around each point
   in the directions the sun can take. The land past the cascades then loses the sun
   wherever the sun stands below that horizon, so a low sun throws long shadows across
   far valleys and darkens the slopes facing away from it.
   Objects on the far land read the horizon of the ground they stand on, lowered by their
   height above it, so a tower in a shaded valley keeps the sun on its top.
   Buildings and trees cast through ``distant object shadows``.
   The far shadows grow in from half of ``shadow fade start``, where the cascades still hold the
   near field, and a cell's shadows fade in over a second once its horizon arrives.
   With ``match sunlight to sun`` off the sunlight never stands below about 14 degrees,
   so the far shadows stay short and fall mostly on steep slopes.
   On an RTX 4090 at 2560x1440 the far shadows cost under 30 microseconds of main pass, inside the
   measurement's noise, and about 30 of the water's reflection. Four threads cover a viewing
   distance of 81920 in three to four seconds after a load, and the load itself takes as long as without it.
   A device whose 3D images are too small for the window gets low detail or fewer cells. A log
   line names the result.
   Vulkan entries only; the OpenGL entry ignores it.
   Has no effect unless ``enable shadows`` is true and ``maximum shadow map distance`` is above zero.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: distant terrain shadow quality
   :type: string
   :range: auto, low, high
   :default: auto

   How finely the horizon is stored, and whether distant objects cast. High keeps a sample every
   128 units and 16 directions, 136 KB per cell: 61 MB at a viewing distance of 81920 and 1.3 MB
   at 8192. It takes about 27 milliseconds of one thread per cell. Low keeps a sample every
   256 units and 8 directions, 18 KB per cell: 8.1 MB at 81920 and 0.2 MB at 8192. It takes about
   3.5 milliseconds per cell and leaves ``distant object shadows`` off, so the far terrain still
   shades. Auto picks high on a machine with at least eight threads and 8 GB of memory, and low
   below that.

.. omw-setting::
   :title: distant object shadows
   :type: boolean
   :range: true, false
   :default: true

   Let distant buildings, towers and trees cast sun shadows beyond ``maximum shadow map distance``.
   One coarse depth map from the sun covers the viewing distance around the camera, 4096 texels
   across, about 40 units a texel at a viewing distance of 81920. It reaches no further than 81920,
   where the terrain horizon also ends, so a longer view keeps that detail and cost.
   Only static objects draw into it, never actors; terrain casts through ``distant terrain shadows``
   instead.
   The map is kept between frames. It redraws when the sun has moved 0.02 degrees, when the camera
   has moved a sixteenth of the map's reach, or half a second after new objects arrive.
   A redraw takes nine frames, a ninth of the map each, while receivers read the previous map.
   On an RTX 4090 at 2560x1440 a ninth costs about 0.1 milliseconds of GPU time and 1.1 at most.
   That averages 0.05 milliseconds a frame at the game's pace of time and 0.19 with the sun
   sweeping ten times as fast. The receivers add about 30 microseconds of main pass.
   The two maps take 128 MB of video memory. With a viewing distance inside the cascades' reach
   the map draws nothing.
   Vulkan entries only; the OpenGL entry ignores it.
   Has no effect unless ``distant terrain shadows`` is true and ``distant terrain shadow quality``
   gives high detail.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: polygon offset factor
   :type: float32
   :range: full 32-bit float range, sensibly >1.0
   :default: 1.1

   Polygon offset factor for shadow map rendering.
   Reduces shadow flicker but may increase Peter Panning.

.. omw-setting::
   :title: polygon offset units
   :type: float32
   :range: full 32-bit float range, sensibly 1 to 10
   :default: 4.0

   Polygon offset units for shadow map rendering.
   Works with offset factor to reduce artifacts.

.. omw-setting::
   :title: normal offset distance
   :type: float32
   :range: full 32-bit float range, sensibly 0 to 2
   :default: 1.0

   Distance along surface normal to project shadow coordinates.
   Reduces flicker with less Peter Panning than polygon offset.

.. omw-setting::
   :title: use front face culling
   :type: boolean
   :range: true, false
   :default: false

   Exclude front faces from shadow maps for performance.
   May increase Peter Panning artifacts.

.. omw-setting::
   :title: split point uniform logarithmic ratio
   :type: float32
   :range: [0, 1]
   :default: 0.5

   Controls balance between logarithmic and uniform split points for shadow splits.
   Adjust when using large view distances or distant terrain.

.. omw-setting::
   :title: split point bias
   :type: float32
   :range: full C++ float range
   :default: 0.0

   Bias parameter used in shadow split computation.
   Non-zero values can cause unusual behavior.

.. omw-setting::
   :title: minimum lispsm near far ratio
   :type: float32
   :range: > 0
   :default: 0.25

   Minimum near/far ratio for Light Space Perspective Shadow Map.
   Controls distribution of shadow detail near and far from the camera.
