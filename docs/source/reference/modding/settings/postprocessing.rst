Post-Processing Settings
########################

.. omw-setting::
   :title: enabled
   :type: boolean
   :range: true, false
   :default: false
   :location: :bdg-success:`Launcher > Settings> Visuals > Post Processing` :bdg-info:`In Game > Options > Video`

   Enable or disable post-processing effects.
   Requires post-processing shaders to be installed.
   The Vulkan entries run the same chain and skip a technique that does not compile there.

.. omw-setting::
   :title: chain
   :type: string
   :location: :bdg-info:`In Game > F2 Menu`

   List of active post-processing effects and their order.
   Recommended to configure via in-game HUD (default key: F2).
   Note: an empty chain does not disable post-processing.
   Has no effect if :ref:`enabled` is false.

.. omw-setting::
   :title: auto exposure speed
   :type: float32
   :range: > 0.0001
   :default: 0.9
   :location: :bdg-success:`Launcher > Settings> Visuals > Post Processing`

   Controls speed of eye adaptation (scene luminance changes between frames).
   Smaller values cause slower adaptation.
   Most noticeable when moving between drastically different lighting (e.g., dark cave to bright sun).
   Has no effect if HDR or :ref:`enabled` is false.

.. omw-setting::
   :title: transparent postpass
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-success:`Launcher > Settings> Visuals > Post Processing`

   Re-renders transparent objects with alpha-clipping using a fixed threshold.
   Important for vanilla content where blended objects disable depth writes and have large alpha margins.

   .. warning::
      Can be performance heavy with vanilla assets.
      For better performance, use alpha-tested foliage mods (e.g., Morrowind Optimization Patch) and disable this setting.
      Disable if no shaders use the depth buffer.

.. omw-setting::
   :title: tone mapping
   :type: boolean
   :range: true, false
   :default: true

   Maps the scene into display range as a built-in stage of the post-processing chain,
   with the tone curve of ``exposure.omwfx`` 1.3 by wareya and Hrnchamd applied at every exposure.
   Colours above the desaturation threshold move toward grey instead of clipping each channel,
   which would shift their hue. The curve compresses highlights so that the :ref:`tone mapping white point`
   reaches full brightness. At the default values a grey at display level 0.5 becomes 0.52, 1.0 becomes 0.90,
   and display levels below 1.37 (linear 2.0) stay below white.
   Turn it off when the chain has its own tone mapper, such as ``exposure.omwfx``,
   because the stage would apply the curve a second time.
   The stage runs right before SMAA, or last when the chain has no SMAA. Gamma and contrast apply after it.
   The stage also adds a soft glow around highlights brighter than a sunlit white surface,
   such as sun glints, flames, spell effects and lit windows at night.
   Fog weakens this glow and thick fog removes it, because volumetric fog already lights the air around lights.
   The glow is left out when the name of a technique in the chain contains ``bloom``.
   When effects run before the stage, or a technique declares ``hdr``, the chain keeps the scene
   in 16-bit floating point colour, so those effects read values above full brightness.
   It works only when :ref:`enabled` is true and has no effect on the OpenGL entry.
   Has no effect while ``lighting upgrades`` in :doc:`shaders` is false.

.. omw-setting::
   :title: tone mapping exposure
   :type: float32
   :range: 0.1-10.0
   :default: 1.0

   Multiplies the scene's linear brightness before tone mapping.
   Has no effect on the OpenGL entry or when :ref:`tone mapping` is false.

.. omw-setting::
   :title: tone mapping desaturation threshold
   :type: float32
   :range: 0.0-2.0
   :default: 1.0

   Linear channel level above which a colour moves toward grey.
   Has no effect on the OpenGL entry or when :ref:`tone mapping` is false.

.. omw-setting::
   :title: tone mapping desaturation rate
   :type: float32
   :range: 0.0-1.0
   :default: 0.05

   How fast a colour above the threshold moves toward grey. Zero keeps every colour.
   Has no effect on the OpenGL entry or when :ref:`tone mapping` is false.

.. omw-setting::
   :title: tone mapping white point
   :type: float32
   :range: 1.0-16.0
   :default: 2.0

   Linear scene level, after exposure, that the tone curve maps to full brightness.
   Higher values keep more highlight detail and darken the whole picture.
   Has no effect on the OpenGL entry or when :ref:`tone mapping` is false.
