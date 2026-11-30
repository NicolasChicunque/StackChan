# Custom Avatars via MicroSD (`/sd/avatars/`)

StackChan Community Suite ships with the classic vector StackChan face by default, and optionally lets you drop your own custom character sprites onto the MicroSD card — without recompiling the firmware.

## 1. Folder & File Names

Create a folder named `avatars` at the root of your MicroSD card (`/sd/avatars/`) and place any of the following LVGL v9 `.bin` sprite files inside:

| Filename | Used for |
| --- | --- |
| `avatar_calm.bin` | Neutral / idle expression (`AI.Agent`, `MCP`, `Alarm`) |
| `avatar_thinking.bin` | Listening / thinking (`AI.Agent`, `MCP`) |
| `avatar_happy.bin` | Happy / speaking (`AI.Agent`, `MCP`, `Alarm` ringing) |
| `avatar_sleepy.bin` | Sleepy / night mode (`AI.Agent`, `Alarm`, `Screensaver`) |
| `avatar_shy.bin` | Sad / shy (`AI.Agent`, `MCP`) |
| `avatar_smug.bin` | Smug / confident (`AI.Agent`, `MCP`, `Screensaver`) |
| `avatar_pouty.bin` | Angry / pouty (`AI.Agent`, `MCP`, `Alarm` ringing) |
| `avatar_calm_music.bin` | Idle expression in `Music`, `Speaker`, `Voice`, `Gemini`, `Alarm`, `Screensaver` |
| `avatar_happy_music.bin` | Active/singing expression in `Music`, `Speaker`, `Voice`, `Gemini`, `Alarm`, `Screensaver` |

If a file is missing (or no MicroSD card is inserted), StackChan automatically falls back to the classic vector face.

## 2. How to Create `.bin` Sprites from PNG

Use the official **LVGL Image Converter** (v9) or `LVGLImage.py` from LVGL v9:

- **Recommended size:** `160×160` to `220×220` px (transparent PNG or matching dark background).
- **Color format:** `RGB565A8` (with transparency) or `RGB565` (opaque).
- **Output format:** `Binary (.bin)` with standard LVGL v9 `lv_image_header_t` header.

Example with LVGL v9's converter script:

```bash
python LVGLImage.py --ofmt BIN --cf RGB565A8 -o ./out my_calm.png
```

Then rename the generated `.bin` files to the names in the table above, copy them to `/sd/avatars/` on your MicroSD card, and select **Custom** in **`SETUP → Avatar Style`**.

## 3. Full-Screen `320×240` Avatars (`/sd/avatars_full/`)

To display crisp edge-to-edge full-screen anime or portrait faces without touching your existing `/sd/avatars/` pack:

1. Place your source PNG/JPG portraits (`calm.png`, `happy.png`, `thinking.png`, `sleepy.png`, `shy.png`, `smug.png`, `pouty.png`) in any folder on your PC.
2. Convert them to native `320×240` LVGL v9 `RGB565` `.bin` files (~150 KB each):

```bash
python firmware/scripts/convert_avatars_full.py ./my_anime_pngs ./avatars_full
```

3. Copy the generated `avatars_full` folder to **`/sd/avatars_full/`** on your MicroSD card.
4. Select **Full Face** in **`SETUP → Avatar Style`** (or say *"switch avatar to full face"* inside **`VOICE`**).

If `/sd/avatars_full/` is not present yet, **Full Face** automatically falls back to a crisp face close-up zoom of your existing `/sd/avatars/` sprites.
