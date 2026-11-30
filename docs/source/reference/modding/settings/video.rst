Video Settings
##############

.. omw-setting::
   :title: resolution x
   :type: int
   :range: > 0
   :default: 800
   :location: :bdg-success:`Launcher > Display` :bdg-info:`In Game > Options > Video`

   This setting determines the horizontal resolution of the OpenMW game window.
   Larger values produce more detailed images within the constraints of your graphics hardware,
   but may reduce the frame rate.

.. omw-setting::
   :title: resolution y
   :type: int
   :range: > 0
   :default: 600
   :location: :bdg-success:`Launcher > Display` :bdg-info:`In Game > Options > Video`

   This setting determines the vertical resolution of the OpenMW game window.
   Larger values produce more detailed images within the constraints of your graphics hardware,
   but may reduce the frame rate.

.. omw-setting::
   :title: window mode
   :type: int
   :range: 0, 1, 2
   :default: 2
   :location: :bdg-success:`Launcher > Display` :bdg-info:`In Game > Options > Video`

   This setting determines the window mode.

   .. list-table::
      :header-rows: 1

      * - Mode
        - Meaning
      * - 0
        - Exclusive fullscreen
      * - 1
        - Windowed fullscreen, borderless window that matches screen resolution
      * - 2
        - Windowed

.. omw-setting::
   :title: screen
   :type: int
   :range: ≥ 0
   :default: 0
   :location: :bdg-success:`Launcher > Display`

   This setting determines which screen the game will open on in multi-monitor configurations.
   This setting is particularly important when the fullscreen setting is true,
   since this is the only way to control which screen is used,
   but it can also be used to control which screen a normal window or a borderless window opens on as well.
   The screens are numbered in increasing order, beginning with 0.

.. omw-setting::
   :title: minimize on focus loss
   :type: boolean
   :range: true, false
   :default: true

   Minimize the OpenMW window if it loses cursor focus. This setting is primarily useful for single screen configurations,
   so that the OpenMW screen in full screen mode can be minimized
   when the operating system regains control of the mouse and keyboard.
   On multiple screen configurations, disabling this option makes it easier to switch between screens while playing OpenMW.

   .. note::
      A minimized game window consumes less system resources and produces less heat,
      since the game does not need to render in minimized state.
      It is therefore advisable to minimize the game during pauses
      (either via use of this setting, or by minimizing the window manually).

   This setting has no effect if the fullscreen setting is false.

   .. note::

      Corresponds to SDL_HINT_VIDEO_MINIMIZE_ON_FOCUS_LOSS.

.. omw-setting::
   :title: window border
   :type: boolean
   :range: true, false
   :default: true
   :location: :bdg-success:`Launcher > Display` :bdg-info:`In Game > Options > Video`

   This setting determines whether there's an operating system border drawn around the OpenMW window.
   If this setting is true, the window can be moved and resized with the operating system window controls.
   If this setting is false, the window has no operating system border.

   This setting has no effect if the fullscreen setting is true.

.. omw-setting::
   :title: antialiasing
   :type: int
   :range: ≥ 0
   :default: 0
   :location: :bdg-success:`Launcher > Display`

   This setting controls anti-aliasing. Anti-aliasing is a technique designed to improve the appearance of polygon edges,
   so they do not appear to be "jagged".
   Anti-aliasing can smooth these edges at the cost of a minor reduction in the frame rate.
   A value of 0 disables anti-aliasing.
   Other values are supported according to the capabilities of your graphics hardware.
   Higher values do a better job of smoothing out the image but have a greater impact on frame rate.
   OpenGL and Vulkan use a sample count supported by the device. Changes require a restart.

.. omw-setting::
   :title: vsync mode
   :type: int
   :range: 0, 1, 2
   :default: 0
   :location: :bdg-success:`Launcher > Display` :bdg-info:`In Game > Options > Video`

   This setting determines whether frame draws are synchronized with the vertical refresh rate of your monitor.
   Enabling this setting can reduce screen tearing,
   a visual defect caused by updating the image buffer in the middle of a screen draw.
   Enabling this option (1 or 2) typically implies limiting the framerate to the refresh rate of your monitor,
   but may also introduce additional delays caused by having to wait until the appropriate time
   (the vertical blanking interval) to draw a frame, and a loss in mouse responsiveness known as 'input lag'.
   Mode 2 of this option corresponds to the use of adaptive vsync. Adaptive vsync is turned off if the framerate
   cannot reach your display's refresh rate. This prevents the input lag from becoming unbearable but may lead to tearing.
   Some hardware might not support this mode, in which case traditional vsync will be used.


.. omw-setting::
   :title: framerate limit
   :type: float32
   :range: ≥ 0.0
   :default: 300

   This setting determines the maximum frame rate in frames per second.
   If this setting is 0.0, the frame rate is unlimited.

   There are several reasons to consider capping your frame rate,
   especially if you're already experiencing a relatively high frame rate (greater than 60 frames per second).
   Lower frame rates will consume less power and generate less heat and noise.
   Frame rates above 60 frames per second rarely produce perceptible improvements in visual quality,
   but may improve input responsiveness.
   Capping the frame rate may in some situations reduce the perception of choppiness
   (highly variable frame rates during game play) by lowering the peak frame rates.

   This setting interacts with the vsync setting in the Video section
   in the sense that enabling vertical sync limits the frame rate to the refresh rate of your monitor
   (often 60 frames per second).
   Choosing to limit the frame rate using this setting instead of vsync may reduce input lag
   due to the game not having to wait for the vertical blanking interval.


.. omw-setting::
   :title: contrast
   :type: float32
   :range: > 0.0
   :default: 1.0

   This setting controls the contrast correction for all video in the game.
   It has been reported to not work on some Linux systems.


.. omw-setting::
   :title: gamma
   :type: float32
   :range: > 0.0
   :default: 1.0
   :location: :bdg-success:`Launcher > Display` :bdg-info:`In Game > Options > Video > Detail Level`

   This setting controls the gamma correction for all video in the game.
   Gamma is an exponent that makes colors brighter if greater than 1.0 and darker if less than 1.0.

   .. warning::

      This setting is only supported on Windows platform. The setting will not be displayed in the in-game menu if not available.


.. omw-setting::
   :title: renderer
   :type: string
   :range: opengl, vulkan 1.4, vulkan 1.3, vulkan 1.2
   :default: vulkan 1.4
   :location: :bdg-success:`Launcher > Display` :bdg-info:`In Game > Options > Video`

   Select the renderer for the next start. The game and launcher list only usable implemented entries.
   The order is Vulkan 1.4, Vulkan 1.3, Vulkan 1.2, OpenGL. Vulkan 1.2 appears in the lists when it is
   requested, running, or standing in for a refused Vulkan 1.3.
   A suitable Vulkan device is required; surface support is checked when the game opens its window.
   Unavailable entries fall back through the implemented entries to OpenGL without changing this saved request.
   A build without Vulkan starts OpenGL for every entry and lists only OpenGL.
   Opening the settings page or probing devices also leaves the request unchanged.

   The game shows its actual renderer and fallback reason. The launcher shows the last startup result.
   The in-game list switches renderers without a restart. The command-line option ``--renderer`` overrides
   the request for one session. Case does not matter; an unknown value logs a warning and reads as ``opengl``.

   ``renderer.status`` beside the log records startup and the first presented frame. If a previous Vulkan
   start did not reach that frame, the next launch of the same build skips that entry and records the reason.
   Blocked entries remain blocked after a successful fallback, preventing repeated crash attempts. A different
   build, or removing the file, retries every entry. A different requested entry can start if it is supported
   and not blocked. A clean device rejection does not count as a crash.


.. omw-setting::
   :title: vulkan device
   :type: int32
   :range: ≥ -1
   :default: -1

   This setting selects the physical device the Vulkan renderer runs on,
   as an index into the list the Vulkan loader reports.
   The default of -1 picks the first device that meets the renderer entry's
   requirements. It prefers a discrete GPU over an integrated one.
   An index that names no device, or a device the entry cannot run on,
   logs a warning and falls back to that automatic choice.
   The setting has no effect under the ``opengl`` renderer.
   The UI shows Automatic and suitable devices when more than one device supports the selected entry.
   Probing does not change a saved index. The in-game list switches devices without a restart.
