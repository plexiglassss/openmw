Water Settings
##############

Under the Vulkan entries, shader water and caustics require ``upgrades = true``; underwater shafts require
``upgrades = true`` in :doc:`weather`.

.. note::
   The Water tab under Options > Video contains reflection, refraction and ripple controls.
   Changes there apply immediately and are saved. Shader mode, caustics and underwater shafts are cfg-only settings.
   It is suggested to stand on the shore of a moderately broad body of water with trees or other objects
   on the far shore to test reflection textures,
   underwater plants in shallow water near by to test refraction textures,
   and some deep water visible from your location to test deep water visibility.

.. omw-setting::
   :title: upgrades
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Visual Upgrades`

   False draws simple animated water the way the OpenGL entry does with ``shader = false``. This disables shader
   water with its reflections, refraction, sunlight scattering, wobbly shores, rain ripples and caustics.
   False takes precedence over the individual settings without changing them; true restores them.
   The in-game checkbox applies at once. No effect on the OpenGL entry, which follows the settings below.

.. omw-setting::
   :title: shader
   :type: boolean
   :range: true, false
   :default: true

   This setting enables or disables the water shader, which results in much more realistic looking water surfaces,
   including reflected objects and a more detailed wavy surface.
   OpenGL and Vulkan support shader water, reflection and refraction.
   Has no effect while ``upgrades`` is false.

.. omw-setting::
   :title: rtt size
   :type: int
   :range: > 0
   :default: 512
   :location: :bdg-info:`In Game > Options > Video > Water`

   The setting determines the size of the texture used for reflection and refraction (if enabled).
   For reflection, the texture size determines the detail of reflected images on the surface of the water.
   For refraction, the texture size determines the detail of the objects on the other side of the plane of water
   (which have a wavy appearance caused by the refraction).
   RTT is an acronym for Render To Texture which allows rendering of the scene to be saved as a texture.
   Higher values produces better visuals and result in a marginally lower frame rate depending on your graphics hardware.

   This setting has no effect if the shader setting is false.
   In the Water tab of the Video panel of the Options menu, the choices are Low (512), Medium (1024) and High (2048).
   It is recommended to use values that are a power of two because this results in more efficient use of video hardware.

.. omw-setting::
   :title: refraction
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Video > Water`

   This setting enables the refraction rendering feature of the water shader.
   Refraction causes deep water to be more opaque
   and objects seen through the plane of the water to have a wavy appearance.
   Enabling this feature results in better visuals, and a marginally lower frame rate depending on your graphics hardware.

   This setting has no effect if the shader setting is false.

.. omw-setting::
   :title: sunlight scattering
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Video > Water`

   This setting enables sunlight scattering.
   This makes incident sunlight seemingly spread through water, simulating the optical property.

   This setting has no effect if refraction is turned off.

.. omw-setting::
   :title: wobbly shores
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-info:`In Game > Options > Video > Water`

   This setting makes shores wobbly.
   The water surface will smoothly fade into the shoreline and wobble based on water normal-mapping, which avoids harsh transitions.

   This setting has no effect if refraction is turned off.

.. omw-setting::
   :title: reflection detail
   :type: int
   :range: 0, 1, 2, 3, 4, 5
   :default: 2
   :location: :bdg-info:`In Game > Options > Video > Water`

   Controls what kinds of things are rendered in water reflections.

   .. list-table::
      :header-rows: 1

      * - Mode
        - Meaning
      * - 0
        - only sky is reflected
      * - 1
        - terrain is also reflected
      * - 2
        - statics, activators, and doors are also reflected
      * - 3
        - items, containers, and particles are also reflected
      * - 4
        - actors are also reflected
      * - 5
        - groundcover objects are also reflected

   In interiors the lowest level is 2.

.. omw-setting::
   :title: rain ripple detail
   :type: int
   :range: 0, 1, 2
   :default: 1
   :location: :bdg-info:`In Game > Options > Video > Water`

   Controls how detailed the raindrop ripples on water are.

   .. list-table::
      :header-rows: 1

      * - Mode
        - Meaning
      * - 0
        - single, non-normal-mapped ring per raindrop
      * - 1
        - normal-mapped raindrops, with multiple rings
      * - 2
        - same as 1, but with a greater number of raindrops

.. omw-setting::
   :title: small feature culling pixel size
   :type: float32
   :range: > 0
   :default: 20.0

   Controls the cutoff in pixels for small feature culling - see the 'Camera' section for more details,
   however this setting in the 'Water' section applies specifically to objects rendered in water reflection
   and refraction textures.

   The setting 'rtt size' interacts with this setting
   because it controls how large a pixel on the water texture (technically called a texel) is in pixels on the screen.

   This setting will have no effect if the shader setting is false,
   or the 'small feature culling' (in the 'Camera' section) is disabled.

.. omw-setting::
   :title: caustics
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   Draws moving caustic lines where the sun shines through the water onto surfaces below it, such as the seabed
   in the shallows and the submerged parts of hulls and piers. Each point shows the pattern from the spot where its
   refracted sun ray crossed the water surface. The lines gather the light that the cells between them lose, so the
   seabed keeps its average brightness. The pattern fades over about 700 units of water depth. It also follows the
   sun's strength with the weather and the time of day, so there are no caustics at night, in overcast weather or
   in rain. Surfaces above the water line get none. Zero leaves vanilla's look and compiles nothing. No effect on
   the OpenGL entry.
   Does not require ``shader`` to be true.

.. omw-setting::
   :title: underwater shafts
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   With the camera under water in daylight, the sun's light scatters in the water as shafts. The sun's shadow maps
   shade them, so hulls, piers, rocks and the player cast dark lanes through them. The surface's caustic pattern
   runs down the shafts at twice the size of the caustics on the seabed. The shafts fade with depth below the
   surface and follow the sun's strength with the weather and the time of day, so there are none at night, in
   overcast weather or in rain. The scattering medium is vanilla's underwater fog: its colour is the colour of the
   scattered light, and its range sets how far along the view the light gathers. The amount of fog at each distance
   matches vanilla. The shafts only brighten it in sunlit water near the surface and darken it in shade and deeper
   down. Needs ``volumetric fog`` in the ``Fog`` section, whose volume contains them. Above water the fog volume is
   unchanged. Zero leaves vanilla's underwater fog and compiles nothing. No effect on the OpenGL entry.
