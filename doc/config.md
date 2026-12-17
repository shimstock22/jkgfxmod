# Editing configuration file (`jkgm.json`)

## Renderer selection in Mysteries of the Sith

Beginning with JKGFXMod v1.0.0-mots.5, the renderer can be
selected through the `jkgfxmod` option in `jkgm.json`.

### JKGFXMod rendering

    {
        "jkgfxmod": true
    }

Enables the JKGFXMod OpenGL renderer, including configurable
output resolution, antialiasing, texture replacements,
bloom, ambient occlusion, parallax mapping, and other
rendering enhancements.

### Original software rendering

    {
        "jkgfxmod": false
    }

Disables the JKGFXMod OpenGL renderer and uses the original
game renderer. JKGFXMod-specific graphics options are
inactive in this mode.

The renderer DLL must remain installed for automatic
display configuration to function.

For recognized Mysteries of the Sith executables:

- The appropriate display driver and acceleration settings
  are selected automatically at startup.
- The 3D Acceleration checkbox is checked when JKGFXMod is
  enabled and unchecked when original software rendering
  is selected.
- The checkbox and its label are dimmed and cannot be
  changed through the standard Display menu.
- Changing renderers requires restarting the game.
- Existing configuration files without the `jkgfxmod`
  option continue to enable JKGFXMod by default.

### Fullscreen and windowed modes

Display mode is selected using the game's command line.

| Launch arguments | Display mode |
|------------------|--------------|
| Without `-windowgui` | Fullscreen |
| With `-windowgui` | Windowed |

When JKGFXMod is active, the command line determines whether
the renderer operates in fullscreen or windowed mode.

Beginning with JKGFXMod v1.0.0-mots.6, `fullscreen` is no
longer a configurable JSON option. Existing configuration
files containing this legacy option remain compatible,
but its value is ignored.

Beginning with JKGFXMod v1.0.0-mots.6, an optional
`windowed_resolution` setting allows independent fullscreen
and windowed output resolutions.

For example:

    {
        "resolution": [ 3440, 1440 ],
        "windowed_resolution": [ 1280, 720 ],
        "hud_scale": 3.0,
        "windowed_hud_scale": 1.0,
        "fov": 122,
        "windowed_fov": 106
    }

Fullscreen launches use `resolution`. Windowed launches use
`windowed_resolution` when specified.

If `windowed_resolution` is absent, null, or invalid, windowed
launches continue to use `resolution`. Both dimensions must
be positive integers representable by the renderer's integer
resolution fields.

The optional `windowed_hud_scale` setting allows independent
HUD scaling in windowed mode. Fullscreen launches use
`hud_scale`. Windowed launches use `windowed_hud_scale`
when specified.

If `windowed_hud_scale` is absent, null, or invalid, windowed
launches continue to use `hud_scale`. The scale must be a
positive finite number within the supported float range.

The selected resolution and HUD scale are applied in memory
before renderer initialization. The configuration file is
not modified.

These settings do not affect original software rendering.

When original software rendering is active, the windowed
launch automatically selects the native DIBsection
640x480 8-bit display mode when available. If the required
driver or mode cannot be found, the original display
selection is retained.

### Field of view (MotS)

Beginning with JKGFXMod v1.0.0-mots.6, recognized Mysteries
of the Sith executables support runtime field of view
configuration through `jkgm.json`.

- `fov` specifies the fullscreen field of view.
- `windowed_fov` specifies the windowed field of view.
- Both accept integer values from 90 through 127 degrees.
- Missing, null, or invalid windowed values fall back to `fov`.
- If no valid applicable value exists, the executable's
  existing field of view is preserved.

FOV configuration works with both JKGFXMod OpenGL rendering
and original software rendering when the renderer DLL is
installed.

The runtime patch supports recognized original and compatible
FOV-patched MotS executables. Unknown instruction signatures
are rejected without applying the override.

Changes require restarting the game. Neither the executable
on disk nor the configuration file is modified.

The FOV implementation is based on lawadr's jkfov project.
See `LICENSE-jkfov.txt` for attribution and license terms.

### Compatibility

Automatic display configuration is intended for recognized
retail Mysteries of the Sith executables and compatible
patched versions that preserve the required executable
addresses and signatures.

Automatic Jedi Knight display profile support is experimental
and has not been validated for this release.

## Configuration reference

The defaults below describe internal fallback values.
The supplied `jkgm.json` may specify different values,
including resolution and antialiasing settings.


| Variable | Explanation | Syntax | Default value |
|----------------|------------------------------|--------|---------------|
| **jkgfxmod** | Enable the JKGFXMod OpenGL renderer. Disable to use the original game renderer. Requires restarting the game. | boolean | `true` |
| **resolution** | Fullscreen output resolution and fallback windowed resolution. | ordered pair (`[ x, y ]`) | `[ 640, 480 ]` |
| **windowed_resolution** | Optional output resolution for windowed launches. Falls back to `resolution` when absent, null, or invalid. | ordered pair (`[ x, y ]`) or `null` | `null` |
| **correct_game_aspect_ratio** | Select whether the game should use a 4:3 aspect ratio. | boolean<br/>(`true` for a 4:3 aspect ratio, or `false` to fill the screen) | `false` |
| **correct_menu_aspect_ratio** | Select whether menus and cutscenes should be stretched to fill the screen. | boolean<br/>(`true` for the original aspect ratio, or `false` for stretched) | `true` |
| **hud_scale** | Fullscreen HUD scale and fallback windowed HUD scale. Use whole integers for best results. | decimal<br/>(ex: 2.0 = 200% scaling) | Default: `1.0` |
| **windowed_hud_scale** | Optional HUD scale for windowed launches. Falls back to `hud_scale` when absent, null, or invalid. | positive decimal or `null` | `null` |
| **fov** | MotS fullscreen FOV and windowed fallback. Preserves executable FOV when unspecified. | integer (90-127) or `null` | `null` |
| **windowed_fov** | Optional MotS windowed FOV. Falls back to `fov`. | integer (90-127) or `null` | `null` |
| **max_anisotropy** | Level of [anisotropic filtering](https://en.wikipedia.org/wiki/Anisotropic_filtering) to use. Can be used even when `enable_texture_filtering` is set to false. | decimal (values taken from [ARB_texture_filter_anisotropic](https://www.khronos.org/registry/OpenGL/extensions/ARB/ARB_texture_filter_anisotropic.txt)): `1.0` to disable,<br/> `2.0` for 2x,<br/> `4.0` for 4x,<br/> `8.0` for 8x,<br/> `16.0` for 16x | Default: `2.0` |
| **antialiasing** | Type and degree of [antialiasing](https://en.wikipedia.org/wiki/Spatial_anti-aliasing) to use. | `null` or object (`{ "type": <type>, "samples": <integer> }`)<br/><br/>**Supported types:**<br/>`MSAA`: Multisample antialiasing smooths the edges of polygons only.<br/>`SSAA`: Supersample antialiasing smooths polygon edges and interiors, but is much more expensive than MSAA.<br/><br/>**Other fields:**<br/>`samples`: The number of antialiasing samples per pixel. Higher values may look better, but are more expensive.<br/>`min_sample_factor`: When used with MSAA, applies some amount of supersampling to polygon interiors. For example, 8xMSAA with a minimum sample factor of 0.25 will apply 2xSSAA to polygon interiors. This can be used to gain some antialiasing for polygon interiors without the full cost of SSAA.| Default: `null` |
| **enable_vsync** | Enable vsync. Due to *Jedi Knight*'s low internal framerate, enabling this option may cause stuttering and dropped frames. | boolean | `false` |
| **enable_bloom** | Use [bloom](https://en.wikipedia.org/wiki/Bloom_(shader_effect)) effect for brighter lights. Requires compatible texture pack. | boolean | Default: `true` |
| **enable_ssao** | Use [screen-space ambient occlusion](https://en.wikipedia.org/wiki/Screen_space_ambient_occlusion) to subtly increase perceived depth in the image. | boolean | `true` |
| **enable_parallax** | Use [parallax occlusion mapping](https://en.wikipedia.org/wiki/Parallax_occlusion_mapping) to add depth to individual textures. Requires compatible texture pack. | boolean | `true` |
| **enable_texture_replacements** | Enable high-resolution replacement materials. Disable to use original game textures without scanning material packs or preloading replacement textures. Other rendering options remain independently configurable. Requires restarting the game after changing this setting. | boolean | `true` |
| **enable_texture_filtering** | Use [bilinear filtering](https://en.wikipedia.org/wiki/Bilinear_filtering) on textures, reducing texture aliasing whilst also making closeup textures blurry.  Disable to use nearest-neighbor filtering instead.<br/>Note that it does not affect [trilinear filtering](https://en.wikipedia.org/wiki/Trilinear_filtering), which is always used, or anisotropic filtering, which is controlled with `max_anisotropy`. | boolean | `true` |
| **enable_posterized_lighting** | Posterize the lighting, introducing noticeable [color banding](https://en.wikipedia.org/wiki/Colour_banding) that simulates the 8-bit lighting of the RenderDroid software renderer. | boolean | `false` |
| **vram_texture_preload_size** | Preloads materials up to a specified amount of video memory. This may reduce stuttering at run-time if material packs are installed on a slow hard drive, but will increase game startup time. | number (megabytes) | `0` |
| **command** | Name of *Jedi Knight* or *Mysteries of the Sith* executable to use. | `"<filename>"` | `"jk.exe"` |
| **data_path** | Path to material and shader patches.<br/>Accepts both absolute and relative [paths](https://en.wikipedia.org/wiki/Path_(computing)#MS-DOS/Microsoft_Windows_style). | `"<folderpath>"` | `"jkgm"` |
| **log_path** | Path to log file.<br/>Accepts both absolute and relative [paths](https://en.wikipedia.org/wiki/Path_(computing)#MS-DOS/Microsoft_Windows_style). | `"<filepath>"`, or `null` to not output to a log | `null` |

<!-- No need to really have this, but I didn't want to remove it yet, in
## HUD Scaling
Recommend values for HUD scaling (based on 360p HUD size and Jedi Outcast/Academy HUD sizes): `2.0` for 720p, `3.0` for 1080p, `4.0` for 1440p, `6.0` for 2160p.
-->
