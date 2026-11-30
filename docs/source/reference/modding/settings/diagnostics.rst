Diagnostics Settings
####################

These settings control the capture tools: a snapshot of one frame (F7 by default)
and a trace of several seconds (F8 by default). Both write one ``.omwcap`` file
holding the build identity, the effective settings, the situation in the world,
the recent frame timings, the tail of ``openmw.log`` and the captured frame.

Both keys work under every renderer, OpenGL included.
F7 writes a snapshot of the current frame.
F8 starts a trace, which records each frame until ``trace seconds`` pass
or F8 is pressed again, and shows the watermark lines on screen while it records.
A trace starts with up to 600 frames from before the key press,
marked as pre-roll, so a stutter that made you press F8 is in the trace.
A frame over twice the median of the last 600 frames, or over 33 ms, is a hitch.
The first hitch of a run, and each later one that is worse, adds a ``hitch`` event
that captures list with their other events.
The event names the frame time and the scope furthest over its own median,
leaving out the scopes that time a wait.
When a trace ends, the watermark lines show its verdict for ten seconds:
the hitch count, the worst frame time and the scope furthest over its median
in that frame, for example ``12 hitches, worst 41 ms, gpu.shadow``.
Under Vulkan, the frame timings carry ``vram_used_mb`` and ``vram_budget_mb``,
the device-local memory in use and the driver's budget for it, read once a second.
With several device-local heaps, each heap also has its own pair.
The OpenGL entry has no such counters.
Each capture is one file named ``clockwork-<time>-<id>.omwcap`` in the capture directory.

The Controls tab of the in-game options lists the keys
as Diagnostics Snapshot and Diagnostics Trace.
To rebind one, click its row and press the new key.
To free F7 or F8, bind the capture action to a key you do not use,
or bind that key to another action, which removes it from the capture action.
If a script also reacts to F7 or F8, the key runs the script and the capture.

.. omw-setting::
   :title: capture directory
   :type: string
   :default: ""

   This setting is the directory captures are written to.
   An empty value writes them next to the screenshots in the user data directory.
   The command line option ``--capture-dir`` overrides it for one session.

.. omw-setting::
   :title: trace seconds
   :type: int
   :range: 3 to 60
   :default: 10

   This setting is the length of a trace started from the trace key or from the
   console command ``trace``. The console command and the command line option
   ``--trace-seconds`` both take a length of their own that overrides it.
   Every trace ends after 600 seconds at most, and a length that is not a
   positive number takes this setting's value.

.. omw-setting::
   :title: watermark on capture
   :type: boolean
   :default: true

   This setting draws three lines into the bottom left of a captured image:
   the build, the renderer and the device, and the cell with the frame number,
   the time and the capture id. The same three lines go into the image metadata
   and into the capture manifest, so a report names the build it came from.
   Turning it off leaves the manifest and the metadata alone.

.. omw-setting::
   :title: trace video
   :type: boolean
   :default: true

   This setting records a small video into each trace under Vulkan:
   frames 320 pixels wide at ten a second, with the watermark lines,
   an 8-bit depth image 160 pixels wide for each frame,
   and a full-size keyframe every two seconds.
   The images go under ``video/`` in the capture, listed in ``video/index.jsonl``
   and counted in ``video/video.json``.
   The video keeps to 6 MiB; keyframes and depth images stop first, at 3 MiB.
   The OpenGL entry records no video, and nothing records between traces.
