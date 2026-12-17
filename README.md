Disclaimer: This fork is part of my Linux/VR setup to make it usable compared to my old Windows setup. Most fixes are designed to only work for me and my setup and to integrate with my other forks. Use at your own risk and expect it to not work for your needs. A lot of code is AI slop mess. My goal is to clean it up, commit by commit, and push upstream so that hopefully one day I don't need to have half of KDE and the VR stack forked just to make the system usable.  
My setup: Fedora, KDE, Nvidia. VR: BSB2. Mostly default setups.  
You can find full details on my current VR setup here: https://github.com/GotoFinal/linux-vr-setup

This is the image editing library behind my [Koko](https://github.com/GotoFinal/koko) fork's editor.

## List of changes

### New editing features

- **Straightening by any angle.** `AnnotationDocument::straighten()` rotates the image by up to 45° either way and crops it to the largest rectangle with the same aspect ratio. Adjusting the angle again replaces the previous one, so it stays a single undo step and the image doesn't shrink further each time. Along the way: a flip combined with a turn moved the canvas off the image, and undoing a crop after a rotation restored the wrong area.
- **Automatic color enhancement.** `AnnotationDocument::autoColorAdjustment()` analyses the image (about 10 ms at any size) and returns a color adjustment that can be previewed and applied like a manual one: white and black points, half of a gray-world correction for color casts (faded out in dark scenes, which are usually lit by colored lamps), a little saturation, and midtones moved towards middle gray without crushing night photos.
- **Shadows, highlights and vignette.** A color matrix can't express these, so they are a separate tone step, applied in linear light and previewed by the viewport. Shadows and highlights keep hues.

### Speed

- **Applying colors is about 50× faster.** A 16 MP photo took about 3.5 s, mostly spent converting every pixel with `powf`. It now uses lookup tables and runs on all cores: about 70 ms, 130 ms for an 8K image.
- **Drawing on large images is fast.** Every mouse move repainted the whole stroke into a full-resolution image and uploaded it as a texture: 144 ms per move on an 8K image. Viewports now paint annotations at screen resolution, only where something changed, and the stroke being drawn is drawn on the GPU. A mouse move now costs about 0.3 ms, releasing the mouse 11-17 ms instead of about 90 ms.
- **Small previews share their scaled image.** Twelve small previews of a 24 MP image (like a row of filter previews) took 100 ms to appear; now 8 ms.
- **A new viewport's texture isn't made twice.**

### Fixes

- **16-bit images had their channels mixed up** (alpha with red, blue with green) on little-endian systems. Gray images now use the whole color matrix instead of only its red row.
- **Gray and CMYK images are converted to sRGB when loaded.** A gray JPEG with a gray ICC profile kept its gray color space, so color adjustments did nothing.
- **Color adjustments are applied in the order they were made.** A new adjustment ran on the colors before the earlier ones, so applying gave something else than the preview: desaturating a warmed image left it tinted.
- **Undoing a color adjustment works for any matrix.** Undo multiplied by the inverse matrix, and one that removes all color has none, so the image stayed gray after undo. Undo now rebuilds the colors from the remaining history.
- **Applying a desaturating adjustment sometimes did nothing**: it used a reference to a temporary matrix that was already gone.
- **A tool's options are updated before its type change is announced**, so setting the crop tool's geometry when it becomes active works.

---

<!--
SPDX-FileCopyrightText: 2020 Carl Schwan <carl@carlschwan.eu>

SPDX-License-Identifier: BSD-2-Clause
-->

# KQuickImageEditor

## Introduction

KQuickImageEditor is a set of QtQuick components providing basic image editing
capabilities.

![Video in action](koko-animation.mp4)

## Examples

An example can be found in [the examples folder](examples).

## License

KQuickImageEditor is a licensed under the Lesser General Public License version
2.1 or later. A copy of the license can be found in
[this repo](LICENSES/LGPL-2.1-or-later.txt).

The examples are licensed under the 2-Clause BSD, that can be found in
[here](LICENSES/BSD-2-Clause.txt).
