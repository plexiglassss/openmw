Settings migrations
###################

Weather categories
==================

The following keys move out of ``Shaders``:

.. list-table::
   :header-rows: 1

   * - Key
     - Canonical category
   * - rainbow
     - Weather
   * - lightning strength
     - Weather
   * - surface weather
     - Weather
   * - surface drying time
     - Weather
   * - puddle reflections
     - Weather
   * - cloud shadows
     - Shadows

Existing files may keep the old category. Within each configuration layer, the canonical key wins when both
forms appear. Otherwise the old key supplies its value. A user override in the old category still overrides a
lower-priority default in the new category. Saving writes only canonical keys and removes active old entries.

The defaults for ``[Water] shader`` and ``refraction`` become true; rainbow and lightning strength become 1.0.
Explicit user values keep their meaning while the weather and water upgrades are on.

Five upgrade switches replace ``[Weather] classic``: ``upgrades`` in ``[Water]``, ``[Weather]`` and
``[Shadows]``, and ``lighting upgrades`` and ``particle upgrades`` in ``[Shaders]``. All default to true;
false draws that group the OpenGL way without rewriting its child settings. A saved
``[Weather] classic = true`` is no longer read, so weather and water draw with their upgrades again.
The OpenGL entry ignores the switches; its water follows ``[Water] shader`` and ``refraction``.
