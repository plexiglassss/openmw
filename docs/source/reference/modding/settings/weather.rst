Weather settings
################

.. omw-setting::
   :title: upgrades
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Visual Upgrades`

   False draws the weather the way the OpenGL entry does. This disables added aerial and volumetric fog with its glow,
   wisps, sky light, storms, carried glow and light shadows, cloud shading, outdoor sky and foliage lighting, sky
   visibility, rainbows, directional lightning, surface weather and puddles, weather-dependent sun shadow softness,
   underwater shafts, which are built from the fog, rain and snow fades and the sun halo's sunlight hue.
   It preserves weather simulation, precipitation and the weather particle occlusion setting.
   Water, lighting, shadows and particles have their own upgrade switches.

   False takes precedence over the individual settings without changing them; true restores them. Wetness,
   snow and dust continue to accumulate and dry while it is false. The in-game checkbox applies at once and
   prepares the shaders the new state needs before play continues. No effect on the OpenGL entry.
   See :doc:`fog`, :doc:`water`, :doc:`shadows` and :doc:`shaders` for the child controls.

.. omw-setting::
   :title: rainbow
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   Draws a faint primary rainbow with the sky, 40.5 to 42.5 degrees around the point opposite the sun, violet inside
   and red outside, when the sun comes out while rain passes or has just passed. Its strength follows the falling rain,
   which the sky remembers for about two minutes after it stops, times the sun's visibility through the weather.
   It shows only against the sky, where the sky's clouds are thin, and only while the sun stands low enough that the
   bow clears the horizon. Zero disables the rainbow and its shader work. No effect on the
   OpenGL entry.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: lightning strength
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   Turns most of each flash into light from the bolt's direction. At 1 the ambient keeps a tenth of the flash as
   cloud light, so shadows stay almost as dark as the storm around them, and the bolt adds four times the other nine
   tenths as direct light. Faces lit by the bolt may go past white. The bolt's light follows the drawn channel
   and fades through a weaker tail. The tail dims continuously. At three quarters of a second, the direct light fades
   out over an eighth of a second, returns to the sun while dark, and fades back in by one and a half seconds, so no shadow
   turns in view. The ambient stays at the storm's level through the dark. Below 1 the light moves only part of the way
   toward the bolt and dims only as far. Above 1 the light comes from the bolt as at 1 and the ambient keeps its tenth,
   while the bolt's light grows with the setting, so at 2 lit faces gain twice as much. The sun cascades follow the
   flash direction and cast its shadows under storm cloud. Land, objects, actors, rain and fog use the same light, and
   wet surfaces catch its glint. Rain and snow catch a quarter of the bolt's light from any side. With shadows
   disabled, the pulse creates no shadow map. The sky's sun stays on its normal orbit.

   Each strike also draws its bolt where the light comes from: a jagged, white-hot channel with a coloured glow, forking
   into thinner and dimmer branches, from the cloud base down to the land. Three to five return strokes tens of
   milliseconds apart light it; the branches show with the first stroke only, and the trunk glows on briefly after the
   last. The clouds around its top light with the strokes and keep a faint glow for one and a half seconds. The glow and
   the lit clouds take three quarters of their hue from the weather's daytime fog colour and a quarter from violet. The
   scene's bolt light flickers with the strokes, and rain seen toward the bolt catches more of it. The channel's lower
   end always lies behind land, buildings or water that still show through the fog, and nearer geometry covers it. Its
   brightness follows the setting.

   Above zero, ash storms and blight storms strike too, with thunder frequency 0.2 (vanilla's thunderstorm has 0.4),
   thunder threshold 0.6, flash decrement 4 and the thunderstorm's thunder sounds. Content can replace each of these by
   setting the matching key for the Ashstorm or Blight weather, such as ``Weather_Ashstorm_Thunder_Frequency``.
   Their flash on the fog, ambient and sun light takes the hue of the weather's daytime fog colour,
   with no channel brighter than the white flash of a thunderstorm.

   Above zero, each flash brightens the sky as much as the fog, so fogged terrain and the sky behind it flash together.

   Zero preserves vanilla's sky, fog, ambient, sun flash and thunder, and draws no bolt. No effect on the OpenGL entry.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: surface weather
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   Rain wets surfaces open to the sky: they darken and take a sheen that mirrors the sky, and level ground gathers
   puddles that shrink as it dries. Walls take less water, in streaks. Ash and blight storms leave dust on open
   upward faces, and snowfall leaves snow; time and wind thin the dust, rain washes it off, and the snow melts once
   the snowfall stops. The precipitation depth map decides what is open, so the ground under a roof or a bridge
   stays dry. Plant leaves let part of the rain through, so the ground under them stays only a little drier and
   the drier patch has soft edges. Wetness builds while rain falls, faster in a thunderstorm, and fades over
   ``surface drying time`` once it stops. It is not saved: a loaded game starts from the weather in force. Interiors
   never change. Zero leaves the frame untouched and compiles nothing. No effect on the OpenGL entry.
   Has no effect while ``upgrades`` is false.

   Each region keeps its own cover history. The visible cover blends within 512 world units of region edges,
   including edges beside regions with no recorded cover. This blend does not change either region's history.

.. omw-setting::
   :title: surface drying time
   :type: float32
   :range: 10.0-1440.0
   :default: 120.0

   Game minutes that soaked ground takes to dry once the rain stops. Settled snow melts over three drying times and
   storm dust thins over four. Waiting, resting and travel count.
   Surface weather state continues to update while ``upgrades`` is false.

.. omw-setting::
   :title: puddle reflections
   :type: string
   :range: sky | screen
   :default: sky

   What puddles mirror. ``sky`` mirrors the sky's colour and the sun's glint; low toward the horizon, where walls
   and hills would hide the sky, the wet ground shows instead. ``screen`` also traces each puddle's reflection through
   this frame's depth and colour, so buildings, lamps and people show in the water; where the ray leaves the screen or
   meets nothing, the ``sky`` reflection shows. ``screen`` copies the frame's opaque colour while the ground is wet
   outdoors.
   Has no effect while ``upgrades`` is false.
   Requires ``surface weather`` above zero and a Vulkan renderer.
