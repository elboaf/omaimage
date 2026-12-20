pragma Singleton
import QtQuick

// The manual, as data. Every topic carries a summary, the steps to
// follow, a worked example and a few tips; a tool topic also carries its
// tool id so the Help window can open straight at the tool in hand and
// show its live shortcut. Content lives here rather than in a document
// so it installs with the program and translates with the interface.
QtObject {
    id: book

    // ---- the tool topics, in the tool grid's own order ----
    readonly property var toolTopics: [
        { tool: 41, title: qsTr("History Brush"),
          summary: qsTr("Restores part of a pixel layer from an earlier state."),
          steps: [qsTr("Open the Paintbrush group. Choose a source in Tool Options, then brush on the same layer.")],
          example: {title: qsTr("Restore texture"), steps: [qsTr("Select the state before a blur. Paint across a detail to bring it back.")] },
          tips: [qsTr("The default source is the state before the first stroke. Pick a new source after resizing or changing the colour profile.")] },
        { tool: 42, title: qsTr("Pattern Stamp"),
          summary: qsTr("Paints a repeating tile anchored at the canvas corner."),
          steps: [qsTr("Open the Clone group. Choose a tile in the Patterns panel and paint.")],
          example: {title: qsTr("Add texture"), steps: [qsTr("Choose a fine texture and lower opacity to shade a wall.")] },
          tips: [qsTr("The pattern stays aligned when you lift the brush.")] },
        { tool: 43, title: qsTr("Sponge"),
          summary: qsTr("Changes colour saturation under the brush."),
          steps: [qsTr("Open the Dodge group. Set Mode to Saturate or Desaturate and adjust opacity.")],
          example: {title: qsTr("Mute a distraction"), steps: [qsTr("Choose Desaturate and brush over a colourful sign.")] },
          tips: [qsTr("Use a soft edge to blend the correction.")] },
        { tool: 44, title: qsTr("Background Eraser"),
          summary: qsTr("Erases the colour sampled at the start of a stroke."),
          steps: [qsTr("Open the Eraser group. Set Tolerance, press on a background colour and drag along its edge.")],
          example: {title: qsTr("Remove a sky"), steps: [qsTr("Start on blue and drag around darker branches.")] },
          tips: [qsTr("Release and start again to sample a different colour.")] },
        { tool: 45, title: qsTr("Magic Eraser"),
          summary: qsTr("Clears matching colours on the selected layer."),
          steps: [qsTr("Open the Eraser group. Set Tolerance and click a colour. Contiguous limits the operation to connected areas.")],
          example: {title: qsTr("Cut out a logo"), steps: [qsTr("Click the plain background. Turn off Contiguous to clear spaces inside letters too.")] },
          tips: [qsTr("Unlock transparency and use a selection to protect nearby areas.")] },
        { tool: 46, title: qsTr("Red Eye"),
          summary: qsTr("Corrects the red pupil nearest a click."),
          steps: [qsTr("Open the Heal group. Set Pupil size to the diameter of the red area, then click once per eye.")],
          example: {title: qsTr("Correct a flash photo"), steps: [qsTr("Zoom in and click a red pupil. A white reflection stays bright.")] },
          tips: [qsTr("Reduce opacity for a subtler correction.")] },
        { tool: 47, title: qsTr("Single Row Marquee"),
          summary: qsTr("Selects one horizontal row across the whole canvas."),
          steps: [qsTr("Open the Rectangle Select group and click a row. Hold Shift to add or Alt to subtract.")],
          example: {title: qsTr("Select a thin stripe"), steps: [qsTr("Click the top edge and fill the selection to add a one-pixel rule.")] },
          tips: [qsTr("Shift and Alt together intersect with the existing selection.")] },
        { tool: 48, title: qsTr("Single Column Marquee"),
          summary: qsTr("Selects one vertical column across the whole canvas."),
          steps: [qsTr("Open the Rectangle Select group and click a column. Hold Shift to add or Alt to subtract.")],
          example: {title: qsTr("Select a pixel"), steps: [qsTr("Select a row, then hold Shift and Alt while clicking a column.")] },
          tips: [qsTr("Zoom in to place the selection precisely.")] },
        { tool: 37, title: qsTr("Magnetic Lasso"),
          summary: qsTr("Snaps a selection outline to nearby edges in the visible image."),
          steps: [qsTr("Open the Lasso group and choose Magnetic Lasso. Set Edge radius to the distance to search on either side."),
                  qsTr("Drag around the subject and release, or click to place points and press Enter to close."),
                  qsTr("Hold Shift to add or Alt to subtract. Esc cancels the outline.")],
          example: {title: qsTr("Follow a roofline"), steps: [qsTr("Click near the corners of a roof against bright sky. Press Enter and inspect the selection edge.")]},
          tips: [qsTr("Reduce the radius near competing edges. Use a little feathering for soft edges.")] },
        { tool: 38, title: qsTr("Patch"),
          summary: qsTr("Copies clean texture into a selected area on a new layer."),
          steps: [qsTr("Open the Heal group and choose Patch. Trace around the area to repair, or use an existing selection."),
                  qsTr("Drag from inside the outline to a clean sample and release."),
                  qsTr("Increase Adaptation to match the lighting at the edges of the repair.")],
          example: {title: qsTr("Repair a wall"), steps: [qsTr("Outline a stain and drag onto similar brickwork. Line up the mortar before releasing.")]},
          tips: [qsTr("All visible layers contribute to the sample. The entire outline must stay inside the canvas.")] },
        { tool: 39, title: qsTr("Content-Aware Move"),
          summary: qsTr("Moves selected content and repairs its old position with surrounding texture."),
          steps: [qsTr("Open the Heal group and choose Content-Aware Move. Trace around the subject."),
                  qsTr("Drag from inside the selection to a new position and release."),
                  qsTr("Inspect the subject and repaired background on their separate layers. Ctrl+Z undoes both.")],
          example: {title: qsTr("Reposition a pebble"), steps: [qsTr("Include a narrow rim of sand in the selection and drag the pebble along the beach.")]},
          tips: [qsTr("Small subjects against repeating textures work best. Esc cancels a drag.")] },
        { tool: 40, title: qsTr("Content-Aware Extend"),
          summary: qsTr("Blends a copy of selected content into a new position and keeps the source."),
          steps: [qsTr("Open the Heal group and choose Content-Aware Extend. Draw a selection or reuse one."),
                  qsTr("Drag from inside the selection and release where the copy should appear.")],
          example: {title: qsTr("Extend a hedge"), steps: [qsTr("Select a section of foliage and drag just beyond the end of the hedge.")]},
          tips: [qsTr("Set Adaptation to zero for an exact colour copy. Raise it to blend with the new surroundings.")] },
        { tool: 36, title: qsTr("Remove"),
          summary: qsTr("Removes a distraction with local AI or nearby texture on a separate layer."),
          steps: [qsTr("Cycle the retouch tools with Shift+J until Remove is selected. Set a brush slightly wider than the distraction."),
                  qsTr("Turn on AI Fill for LaMa, or leave it off to copy nearby texture. Paint over the object and release. A selection limits the stroke."),
                  qsTr("The result appears on a new layer. Ctrl+Z restores the original. Esc cancels a stroke or calculation.")],
          example: {title: qsTr("Remove a small distraction"), steps: [qsTr("Paint over a small mark surrounded by repeating texture. Use several small strokes if the background varies.")]},
          tips: [qsTr("Choose Select > Object, select the object and apply. Go straight to Edit > AI Fill to keep the original layer intact. If you already pressed Delete, keep the selection and use AI Fill to repair the hole."),
                 qsTr("Samples visible layers together. Complex perspective and unique structures can need Clone or Heal corrections.")] },
        { tool: 34, title: qsTr("Quick Selection"),
          summary: qsTr("Grows a brushed selection using colour and edge information in the visible image."),
          steps: [qsTr("Cycle the W tool group with Shift+W to Quick Selection."),
                  qsTr("Choose a brush smaller than the subject and paint inside it. Release to calculate the selection."),
                  qsTr("Hold Alt and paint unwanted background to remove it. Choose Select → Select and Mask to adjust the edges.")],
          example: {title: qsTr("Select a coloured object"), steps: [qsTr("Paint a short stroke through its centre. Continue adding missed regions with more strokes.")]},
          tips: [qsTr("Esc cancels a stroke; during calculation, Esc or Cancel keeps the previous selection."),
                 qsTr("Analyses visible layers at up to 1024 pixels on the long edge. Fine hair and transparent edges need Foreground Select or further mask editing.")] },
        { tool: 35, title: qsTr("Object Selection"),
          summary: qsTr("Estimates the foreground inside a rectangle using its colours and edges."),
          steps: [qsTr("Cycle Shift+W to Object Selection and drag a rectangle around the whole subject."),
                  qsTr("Leave some background outside the rectangle so the tool can distinguish foreground from background."),
                  qsTr("Shift adds, Alt subtracts, and Shift+Alt intersects. Refine the result with Quick Selection or Select → Select and Mask.")],
          example: {title: qsTr("Isolate an object"), steps: [qsTr("Draw around it with a small margin of background, then release. The selection should follow its outline.")]},
          tips: [qsTr("This toolbar tool estimates edges from visible colours. Choose Select → Object for SAM text prompts, clicks, boxes and multiple areas."),
                 qsTr("Analysis is limited to 1024 pixels on the long edge; inspect small details and refine the mask before finishing.")] },
        { tool: 33, title: qsTr("Magic Wand"),
          summary: qsTr("Selects pixels similar to the colour you click, without changing image pixels."),
          steps: [qsTr("Choose Magic Wand and click a colour. W recalls the last selection tool. Shift+W cycles Magic Wand, Quick Selection and Object Selection."),
                  qsTr("If the whole picture is selected, press Ctrl+D, turn on Contiguous and lower Tolerance from its default of 32. Try 0 for an exact match. Turn off Contiguous to match separate areas."),
                  qsTr("Hold Shift to add, Alt to subtract, or Shift+Alt to intersect with the existing selection."),
                  qsTr("Enable Sample merged to read visible layers together; otherwise select one layer. Anti-alias and Feather soften the edge.")],
          example: {title: qsTr("Select a flat background"), steps: [qsTr("Click the background, Shift-click any missed islands, then invert the selection to work on the subject.")]},
          tips: [qsTr("Select transparent allows a click on empty pixels to select transparency. Diagonal neighbours joins regions that touch only at a corner."),
                 qsTr("Exit Quick Mask before using the wand. Ctrl+D deselects; Ctrl+Z undoes a selection click.")] },
        { tool: 31, title: qsTr("Hand"), summary: qsTr("Moves the view without changing the image."),
          steps: [qsTr("Press H and drag the canvas."), qsTr("Press a different tool key to continue editing.")],
          example: { title: qsTr("Inspect a large photo"), steps: [qsTr("Zoom in, press H, then drag to the next area.")] },
          tips: [qsTr("Hold Space to pan temporarily while using another tool.")] },
        { tool: 32, title: qsTr("Zoom"), summary: qsTr("Changes the view scale around the point you click."),
          steps: [qsTr("Press Z and click to zoom in."), qsTr("Hold Alt and click to zoom out.")],
          example: { title: qsTr("Inspect a detail"), steps: [qsTr("Press Z and click the detail, then Ctrl+0 to see the whole image again.")] },
          tips: [qsTr("Ctrl+1 shows actual pixels.")] },
        {
            tool: 8, title: qsTr("Move"),
            summary: qsTr("Moves the selected layer, or whatever is inside a selection, around the canvas."),
            steps: [
                qsTr("Select the layer you want to move in the Layers panel."),
                qsTr("Drag on the canvas. The whole layer follows the pointer."),
                qsTr("Hold Shift while dragging to keep the move straight, horizontally or vertically."),
                qsTr("With a selection active, only the selected pixels move.")
            ],
            example: {
                title: qsTr("Nudge a logo into the corner"),
                steps: [
                    qsTr("Click the logo layer in the Layers panel."),
                    qsTr("Press V, then drag the logo roughly where you want it."),
                    qsTr("Press the arrow keys to nudge it a pixel at a time, or Shift and an arrow key for ten.")
                ]
            },
            tips: [
                qsTr("The Move tool also picks up guides when Show Guides is on: drag one off a ruler, or drag it back to a ruler to remove it."),
                qsTr("Lock the pixels of a layer in the Layers panel if you want to be sure you cannot move it by accident.")
            ]
        },
        {
            tool: 7, title: qsTr("Rectangle Select"),
            summary: qsTr("Marks a rectangular area. Everything you do afterwards happens inside it and nowhere else."),
            steps: [
                qsTr("Drag a rectangle on the canvas."),
                qsTr("Drag its edges or corners to adjust it before you use it."),
                qsTr("Hold Shift as you start a new drag to add to the selection, Alt to take away from it."),
                qsTr("Choose Select then None, or press Ctrl+D, when you are finished with it.")
            ],
            example: {
                title: qsTr("Brighten only the sky"),
                steps: [
                    qsTr("Choose Rectangle Select and drag a rectangle over the sky."),
                    qsTr("Open Image, Adjustments, then Levels and lift the midtones."),
                    qsTr("Press Ctrl+D to drop the selection. Only the sky changed.")
                ]
            },
            tips: [
                qsTr("Choose Fixed Ratio and set both values to 1 for a square. Return to Normal to draw freely."),
                qsTr("Select → Modify → Feather softens the selection edge.")
            ]
        },
        {
            tool: 9, title: qsTr("Ellipse Select"),
            summary: qsTr("The same as Rectangle Select, but round."),
            steps: [
                qsTr("Drag on the canvas. The ellipse fills the box you drag."),
                qsTr("Choose Fixed Ratio and set both values to 1 for a circle. Choose Normal to draw freely."),
                qsTr("Shift and Alt add to and subtract from an existing selection, as with any selection tool.")
            ],
            example: {
                title: qsTr("Vignette a portrait"),
                steps: [
                    qsTr("Press Shift+M until Ellipse Select is active, then drag around the face."),
                    qsTr("Choose Select then Invert so the surroundings are selected instead."),
                    qsTr("Feather the selection generously, then darken it in Levels.")
                ]
            },
            tips: [ qsTr("A selection you will want again can be saved: Select then Save Selection keeps it with the document.") ]
        },
        {
            tool: 10, title: qsTr("Lasso"),
            summary: qsTr("Draws a selection freehand, for shapes no rectangle or ellipse will follow."),
            steps: [
                qsTr("Drag around the subject. The outline follows the pointer."),
                qsTr("Release near where you started and the outline closes itself."),
                qsTr("Press Enter to commit the selection, or Escape to throw the outline away.")
            ],
            example: {
                title: qsTr("Lift a hand-drawn shape out of a scan"),
                steps: [
                    qsTr("Press L and trace slowly around the shape."),
                    qsTr("Press Enter to turn the outline into a selection."),
                    qsTr("Press Ctrl+J to duplicate just that shape onto a layer of its own.")
                ]
            },
            tips: [
                qsTr("Zoom in before you trace. A steadier line at 200 per cent beats a fast one at 50."),
                qsTr("For a subject with a complicated edge, such as hair, try Foreground Select instead.")
            ]
        },
        {
            tool: 11, title: qsTr("Crop"),
            summary: qsTr("Trims the canvas down to the part of the picture you want to keep."),
            steps: [
                qsTr("Drag the area you want to keep."),
                qsTr("Drag the edges and corners to adjust it."),
                qsTr("Press Enter to crop, or Escape to leave the picture as it was.")
            ],
            example: {
                title: qsTr("Straighten and crop a horizon"),
                steps: [
                    qsTr("Pick Measure and drag a line along the horizon."),
                    qsTr("Press Straighten Layer in the options bar. The picture turns until the horizon is level."),
                    qsTr("Press C, drag the frame you want, and press Enter.")
                ]
            },
            tips: [ qsTr("Cropping changes the canvas size. To make more room instead, use Image then Canvas Size.") ]
        },
        {
            tool: 12, title: qsTr("Free Transform"),
            summary: qsTr("Scales, rotates, shears and distorts the selected layer, all from one frame."),
            steps: [
                qsTr("Press Ctrl+T. A frame with handles appears around the layer."),
                qsTr("Drag a corner to scale. Keep Proportions is on by default; Shift temporarily reverses it and Alt scales around the centre."),
                qsTr("Drag just outside a corner to rotate; Shift snaps to 15-degree steps."),
                qsTr("Hold Ctrl to distort a corner or shear a side. Ctrl+Alt+Shift moves a pair of corners in perspective. Modifiers can change while you drag."),
                qsTr("Press Enter to apply, or Escape to cancel.")
            ],
            example: {
                title: qsTr("Fit a photo into a frame in another picture"),
                steps: [
                    qsTr("Paste the photo in as a layer and press Ctrl+T."),
                    qsTr("Scale it roughly to size, then use Perspective to pull each corner onto a corner of the frame."),
                    qsTr("Press Enter, then set the layer to Multiply if you want the frame texture to show through.")
                ]
            },
            tips: [
                qsTr("Scale, Rotate and Perspective are the same transform with one job each. They live in the group under this cell."),
                qsTr("For repeated resizing, convert the layer to a Smart Object first to retain its original source.")
            ]
        },
        {
            tool: 2, title: qsTr("Color Picker"),
            summary: qsTr("Takes a colour out of the picture and makes it the foreground colour."),
            steps: [
                qsTr("Click anywhere on the canvas. The foreground swatch takes that colour."),
                qsTr("Hold Alt while using a paint tool to pick a colour without leaving the brush.")
            ],
            example: {
                title: qsTr("Match a retouch to the skin around it"),
                steps: [
                    qsTr("Choose the Paintbrush and hold Alt."),
                    qsTr("Click the skin just beside the blemish. The brush takes that exact colour."),
                    qsTr("Let go of Alt and paint at a low opacity.")
                ]
            },
            tips: [
                qsTr("Shift-click on the canvas drops a sample point. The Info panel then watches that spot as you work."),
                qsTr("The picker reads the composed picture, not the layer, so it sees what you see.")
            ]
        },
        {
            tool: 21, title: qsTr("Rotate View"),
            summary: qsTr("Turns the view so you can draw at a comfortable angle. The picture itself never moves."),
            steps: [
                qsTr("Drag on the canvas to turn the view."),
                qsTr("Hold Shift to snap to fifteen degree steps."),
                qsTr("Click Reset View in the options bar or choose View → Rotate View → Reset View.")
            ],
            example: {
                title: qsTr("Ink a long curve without twisting your wrist"),
                steps: [
                    qsTr("Press R and turn the canvas until the curve runs comfortably left to right."),
                    qsTr("Draw the stroke with the Ink tool."),
                    qsTr("Choose Reset View to put the view back.")
                ]
            },
            tips: [ qsTr("Nothing about the document changes, so this is always safe. It is not saved with the file.") ]
        },
        {
            tool: 0, title: qsTr("Paintbrush"),
            summary: qsTr("Paints a soft-edged stroke in the foreground colour."),
            steps: [
                qsTr("Pick a colour, then drag on the canvas."),
                qsTr("Set Size, Hardness and Opacity in the options bar above the canvas."),
                qsTr("Press the square bracket keys to make the brush smaller or larger as you work."),
                qsTr("Turn Dynamics on to let pen pressure drive size or opacity.")
            ],
            example: {
                title: qsTr("Paint a soft shadow under an object"),
                steps: [
                    qsTr("Add a new layer below the object and set it to Multiply."),
                    qsTr("Take a large soft brush, around ten per cent opacity, in a mid grey."),
                    qsTr("Build the shadow up in several passes rather than one heavy stroke.")
                ]
            },
            tips: [
                qsTr("Smoothing, in Tool Options, steadies a shaky line. Turn it up for long curves and down for detail."),
                qsTr("Brushes, including imported ones, live in the Brushes panel. Star the ones you use.")
            ]
        },
        {
            tool: 3, title: qsTr("Pencil"),
            summary: qsTr("Paints with a hard edge and no blending, one pixel either painted or not."),
            steps: [
                qsTr("Drag on the canvas."),
                qsTr("Keep the size small for pixel work; every edge stays crisp.")
            ],
            example: {
                title: qsTr("Clean up a one-pixel line"),
                steps: [
                    qsTr("Zoom to 800 per cent."),
                    qsTr("Set the Pencil to a size of one."),
                    qsTr("Click each stray pixel to paint it, or hold Alt first to pick the colour beside it.")
                ]
            },
            tips: [ qsTr("Use the Pencil, not the Paintbrush, for pixel art and for masks that must stay hard-edged.") ]
        },
        {
            tool: 4, title: qsTr("Airbrush"),
            summary: qsTr("Sprays colour that builds up while you hold still, like a real airbrush."),
            steps: [
                qsTr("Drag slowly on the canvas."),
                qsTr("Set Rate in the options bar to control how fast the colour builds."),
                qsTr("Pause in one place and the colour keeps deepening.")
            ],
            example: {
                title: qsTr("Add a warm glow to one side of a face"),
                steps: [
                    qsTr("Pick a soft warm colour and a very low Rate."),
                    qsTr("Work in slow circles on a new layer set to Overlay."),
                    qsTr("Lower the layer opacity until it only just shows.")
                ]
            },
            tips: [ qsTr("The Airbrush rewards patience. If it looks blotchy, drop the Rate and build it up again.") ]
        },
        {
            tool: 27, title: qsTr("Ink"),
            summary: qsTr("A calligraphic nib whose stroke widens and narrows with speed and direction."),
            steps: [
                qsTr("Drag on the canvas."),
                qsTr("Set the nib shape, its aspect and its angle in Tool Options."),
                qsTr("Draw faster for a thinner line, slower for a fuller one.")
            ],
            example: {
                title: qsTr("Letter a heading by hand"),
                steps: [
                    qsTr("Choose Ink in Window → Tool Choices. In Tool Options set the nib angle to about forty degrees."),
                    qsTr("Raise the aspect so the nib is clearly flat rather than round."),
                    qsTr("Write the word in one flowing movement; the thicks and thins follow the direction.")
                ]
            },
            tips: [ qsTr("Turn the canvas with Rotate View first if the angle of the nib fights the angle of your hand.") ]
        },
        {
            tool: 1, title: qsTr("Eraser"),
            summary: qsTr("Takes paint away, leaving transparency, or the background colour on a layer with no transparency."),
            steps: [
                qsTr("Drag on the canvas."),
                qsTr("Size, Hardness and Opacity work exactly as they do for the Paintbrush.")
            ],
            example: {
                title: qsTr("Blend two photographs together"),
                steps: [
                    qsTr("Put one photograph on a layer above the other."),
                    qsTr("Take a large soft eraser at about thirty per cent opacity."),
                    qsTr("Wipe gently along the join until the top picture fades into the one beneath.")
                ]
            },
            tips: [
                qsTr("A layer mask is usually better than the Eraser: paint black on the mask to hide, white to bring back, and nothing is lost."),
                qsTr("Add one with the mask button at the foot of the Layers panel.")
            ]
        },
        {
            tool: 6, title: qsTr("Clone"),
            summary: qsTr("Copies pixels from one part of the picture to another as you paint."),
            steps: [
                qsTr("Alt-click the place you want to copy from. That sets the source."),
                qsTr("Paint somewhere else. The source travels with your stroke."),
                qsTr("Alt-click again whenever you want a fresh source.")
            ],
            example: {
                title: qsTr("Remove a lamp post from a sky"),
                steps: [
                    qsTr("Alt-click a clean patch of sky at the same brightness."),
                    qsTr("Paint over the post with a soft brush, in short strokes."),
                    qsTr("Re-sample often so the sky gradient stays believable.")
                ]
            },
            tips: [
                qsTr("Clone on an empty layer above the picture, with Sample Merged on, and you can undo any part of it later."),
                qsTr("If the result repeats visibly, take the source from further away and vary it.")
            ]
        },
        {
            tool: 5, title: qsTr("Smudge"),
            summary: qsTr("Pushes colour around as though the paint were still wet."),
            steps: [
                qsTr("Drag across the canvas. Colour smears in the direction you move."),
                qsTr("A short stroke nudges; a long one drags colour a long way.")
            ],
            example: {
                title: qsTr("Soften a hard join between two colours"),
                steps: [
                    qsTr("Take a medium soft brush."),
                    qsTr("Make small strokes back and forth across the join, never along it."),
                    qsTr("Stop as soon as the join stops announcing itself.")
                ]
            },
            tips: [ qsTr("Smudge is destructive: it changes the layer under it. Work on a duplicate if you might change your mind.") ]
        },
        {
            tool: 29, title: qsTr("Perspective Clone"),
            summary: qsTr("Clones along a surface that recedes, so the copy shrinks as the surface does."),
            steps: [
                qsTr("With Mode set to Perspective, drag the grid so it lies on the surface, a wall or a floor."),
                qsTr("Switch Mode to Paint in Tool Options."),
                qsTr("Ctrl-click to set the source, then paint. The copy follows the perspective.")
            ],
            example: {
                title: qsTr("Extend a tiled floor"),
                steps: [
                    qsTr("Lay the grid along the tile lines so it matches their vanishing point."),
                    qsTr("Switch to Paint and Ctrl-click a clean run of tiles."),
                    qsTr("Paint into the empty area. The tiles arrive at the right size for their distance.")
                ]
            },
            tips: [ qsTr("Getting the grid right is most of the job. Take time over it before you paint a single stroke.") ]
        },
        {
            tool: 22, title: qsTr("Heal"),
            summary: qsTr("Copies texture from elsewhere but keeps the colour and brightness of where you paint."),
            steps: [
                qsTr("Alt-click a clean area to set the source."),
                qsTr("Paint over the blemish. The texture arrives, the surrounding tone stays.")
            ],
            example: {
                title: qsTr("Remove a spot from a cheek"),
                steps: [
                    qsTr("Alt-click clear skin nearby, at a similar angle to the light."),
                    qsTr("Click once on the spot with a brush a little larger than it."),
                    qsTr("Repeat rather than scrubbing; single clicks blend better.")
                ]
            },
            tips: [
                qsTr("Heal near an edge, such as a hairline, will drag that edge in. Clone is safer there."),
                qsTr("Keep the brush only slightly larger than the mark you are removing.")
            ]
        },
        {
            tool: 23, title: qsTr("Dodge / Burn"),
            summary: qsTr("Lightens or darkens by hand, the way a printer would hold back or burn in part of a print."),
            steps: [
                qsTr("Choose Dodge to lighten or Burn to darken in the options bar."),
                qsTr("Set Range to Shadows, Midtones or Highlights so you only affect that part of the tonal scale."),
                qsTr("Paint over the area. Build it slowly with a low Exposure.")
            ],
            example: {
                title: qsTr("Bring out the eyes in a portrait"),
                steps: [
                    qsTr("Set Dodge, Range to Highlights, Exposure to about ten per cent."),
                    qsTr("Brush lightly over the catchlights."),
                    qsTr("Switch to Burn on Shadows and deepen the lashes a touch.")
                ]
            },
            tips: [ qsTr("Low exposure and several passes always beat one heavy pass. The effect is hard to undo by eye once overdone.") ]
        },
        {
            tool: 16, title: qsTr("Bucket Fill"),
            summary: qsTr("Floods an area with the foreground colour, stopping where the colour changes."),
            steps: [
                qsTr("Click inside the area you want filled."),
                qsTr("Raise Tolerance if the fill stops too early, lower it if it leaks."),
                qsTr("Ctrl-click fills with the background colour instead.")
            ],
            example: {
                title: qsTr("Colour a line drawing"),
                steps: [
                    qsTr("Put the line art on its own layer, set to Multiply."),
                    qsTr("Make a layer underneath for colour."),
                    qsTr("Click inside each shape with the bucket. The lines above keep the edges tidy.")
                ]
            },
            tips: [ qsTr("A fill that leaves a pale halo usually needs a slightly higher Tolerance, or a line drawing with no gaps.") ]
        },
        {
            tool: 17, title: qsTr("Gradient"),
            summary: qsTr("Blends smoothly from one colour to another across the drag you make."),
            steps: [
                qsTr("Drag from where the gradient should start to where it should end."),
                qsTr("It runs from the foreground colour to the background colour by default."),
                qsTr("Pick a different gradient in the Gradients panel to use that instead.")
            ],
            example: {
                title: qsTr("Darken a bright sky towards the top"),
                steps: [
                    qsTr("Add a filter mask to a live darkening adjustment."),
                    qsTr("With black and white as your colours, drag the gradient down from the top of the sky."),
                    qsTr("The darkening now fades away as it comes down the frame.")
                ]
            },
            tips: [
                qsTr("Hold Shift while dragging to keep the gradient perfectly straight."),
                qsTr("Double-click a gradient in its panel to open the editor and change its stops.")
            ]
        },
        {
            tool: 18, title: qsTr("Text"),
            summary: qsTr("Adds text that stays editable until you decide otherwise."),
            steps: [
                qsTr("Click for a single line, or drag a box for text that wraps inside it."),
                qsTr("Type. Use Character for font, size, tracking and leading. Open it from Window > Character or the T icon beside the right panels."),
                qsTr("Use Paragraph for alignment, point/paragraph conversion and box width and height. Leading adds space to the font's normal line spacing; zero keeps its normal spacing."),
                qsTr("Click any existing text with this tool to edit it again."),
                qsTr("Browse fonts opens a browser that previews your own words."),
                qsTr("If a font is missing, preview the suggestion or pick another installed font. Choose Use Replacement Font to keep the text editable. You can also do this later in Type > Font Manager.")
            ],
            example: {
                title: qsTr("Put a caption in the corner"),
                steps: [
                    qsTr("Press T and drag a box in the lower corner."),
                    qsTr("Type the caption; it wraps to the width of the box."),
                    qsTr("Add a Drop Shadow layer style if the text sits on a busy picture.")
                ]
            },
            tips: [
                qsTr("Text stays live in the saved document. Exporting to a flat format turns it into pixels, as it must."),
                qsTr("Star the fonts you use often in the font browser and they come to the top of the list.")
            ]
        },
        {
            tool: 19, title: qsTr("Shape"),
            summary: qsTr("Draws rectangles, ellipses, polygons, stars and lines, filled or stroked."),
            steps: [
                qsTr("Choose the shape in Tool Options."),
                qsTr("Drag on the canvas to draw it."),
                qsTr("Hold Shift to keep it regular, a square rather than a rectangle, or an angle in steps."),
                qsTr("Choose Fill, Stroke, or a Shape Layer that stays editable.")
            ],
            example: {
                title: qsTr("Box out an area of a screenshot"),
                steps: [
                    qsTr("Choose the rectangle, set Stroke rather than Fill, and pick a Weight of about three."),
                    qsTr("Set the foreground colour to something that stands out."),
                    qsTr("Drag the box around the part you want to point at.")
                ]
            },
            tips: [ qsTr("A Shape Layer can be resized later without going soft. A filled shape is pixels from the moment you draw it.") ]
        },
        {
            tool: 20, title: qsTr("Pen"),
            summary: qsTr("Draws precise paths with straight runs and smooth curves, for outlines and selections."),
            steps: [
                qsTr("Click to place a corner point. Click and drag to pull a curve out of the point."),
                qsTr("Click the first point again to close the path, or press Enter to leave it open."),
                qsTr("With no path being drawn, drag a point to move it or a handle to bend the curve."),
                qsTr("Backspace removes the last point; Escape drops the whole stroke.")
            ],
            example: {
                title: qsTr("Cut out a bottle cleanly"),
                steps: [
                    qsTr("Trace the bottle with the Pen, dragging on the curves and clicking on the corners."),
                    qsTr("Close the path, then turn it into a selection from the Paths panel."),
                    qsTr("Add a layer mask so the cut-out can still be adjusted afterwards.")
                ]
            },
            tips: [
                qsTr("Fewer points make a smoother path. Place them where the curve changes direction, not evenly."),
                qsTr("Alt-drag a point to pull its handles out again; Alt-click makes it a corner.")
            ]
        },
        {
            tool: 25, title: qsTr("Measure"),
            summary: qsTr("Measures a distance and an angle, and can straighten a layer to the line you drew."),
            steps: [
                qsTr("Drag a line across the canvas. The length and angle appear in the options bar."),
                qsTr("Drag either end to adjust it. Shift constrains the line to forty-five degree steps."),
                qsTr("Press Straighten Layer to turn the layer until that line lies flat."),
                qsTr("Press Escape to clear the line.")
            ],
            example: {
                title: qsTr("Level a crooked scan"),
                steps: [
                    qsTr("Draw the measure line along an edge that should be horizontal."),
                    qsTr("Press Straighten Layer."),
                    qsTr("Crop away the corners the rotation left empty.")
                ]
            },
            tips: [ qsTr("Straighten picks whichever is nearer, flat or upright, so a vertical edge works just as well.") ]
        },
        {
            tool: 24, title: qsTr("Blur / Sharpen"),
            summary: qsTr("Softens or sharpens just where you paint."),
            steps: [
                qsTr("Choose Blur or Sharpen in the options bar."),
                qsTr("Paint over the area. The effect builds with each pass.")
            ],
            example: {
                title: qsTr("Push a distracting background back"),
                steps: [
                    qsTr("Choose Blur with a large soft brush."),
                    qsTr("Paint over the background, keeping well clear of the subject edge."),
                    qsTr("Stop before it looks smeared; a little goes a long way.")
                ]
            },
            tips: [ qsTr("For a whole layer, the Gaussian Blur filter is faster and gives you a preview and a number.") ]
        },
        {
            tool: 26, title: qsTr("Foreground Select"),
            summary: qsTr("Selects a difficult subject in three steps: outline it, mark what it is, let the edge be worked out."),
            steps: [
                qsTr("For an existing selection, choose Select > Refine Edge Brush and set the uncertain edge radius; this skips the outline step."),
                qsTr("Drag, or click points, roughly around the subject, then press Enter."),
                qsTr("Paint over the parts that are definitely the subject."),
                qsTr("Switch to Background and paint what definitely is not. Unknown removes a mark."),
                qsTr("Press Preview mask to see the matte, then Select to turn it into a selection.")
            ],
            example: {
                title: qsTr("Select a person with untidy hair"),
                steps: [
                    qsTr("Outline loosely, well outside the hair, and press Enter."),
                    qsTr("Paint a broad stroke down the body and through the solid part of the hair."),
                    qsTr("Paint the background either side of the head, then Preview and Select.")
                ]
            },
            tips: [
                qsTr("Rough marks work better than careful ones. You are saying which is which, not tracing."),
                qsTr("Escape on the canvas cancels the draft, deselects and returns to Move. Choose Foreground Select again for a new outline.")
            ]
        },
        {
            tool: 13, title: qsTr("Scale"),
            summary: qsTr("Resizes the selected layer from a frame with handles."),
            steps: [
                qsTr("Drag a corner handle to resize."),
                qsTr("Keep Proportions is on by default. Hold Shift to reverse it temporarily, or Alt to scale around the centre."),
                qsTr("Press Enter to apply, Escape to cancel.")
            ],
            example: {
                title: qsTr("Fit a pasted logo to a product"),
                steps: [
                    qsTr("Paste the logo, then pick Scale from More tools (the ellipsis on the left)."),
                    qsTr("Leave Keep Proportions on and drag a corner until it is the right size."),
                    qsTr("Press Enter.")
                ]
            },
            tips: [ qsTr("Enlarging invents pixels. Scale down from something large where you can.") ]
        },
        {
            tool: 14, title: qsTr("Rotate"),
            summary: qsTr("Turns the selected layer about its centre."),
            steps: [
                qsTr("Drag to turn the layer."),
                qsTr("Hold Shift to snap to fifteen degree steps."),
                qsTr("Press Enter to apply, Escape to cancel.")
            ],
            example: {
                title: qsTr("Tilt a label onto a bottle"),
                steps: [
                    qsTr("Rotate the label until it follows the line of the bottle."),
                    qsTr("Press Enter, then use Perspective to lean the ends away from you.")
                ]
            },
            tips: [ qsTr("To turn the whole picture rather than one layer, use Image then Image Rotation.") ]
        },
        {
            tool: 15, title: qsTr("Perspective"),
            summary: qsTr("Pulls the four corners of a layer independently, so it can lean away into the distance."),
            steps: [
                qsTr("Drag each corner where you want it."),
                qsTr("Press Enter to apply, Escape to cancel.")
            ],
            example: {
                title: qsTr("Put artwork onto a poster on a wall"),
                steps: [
                    qsTr("Bring the artwork in as a layer over the photograph."),
                    qsTr("Drag each corner onto the matching corner of the poster."),
                    qsTr("Press Enter and set the layer to Multiply so the wall texture shows.")
                ]
            },
            tips: [ qsTr("Perspective Clone does the same trick for cloning rather than for a whole layer.") ]
        },
        {
            tool: 28, title: qsTr("Handle Transform"),
            summary: qsTr("Transforms by pinning up to four points and dragging one of them."),
            steps: [
                qsTr("Click to place handles, up to four."),
                qsTr("Drag a handle. One handle moves, two scale and rotate, three shear, four bend the perspective."),
                qsTr("Press Enter to apply, Escape to cancel.")
            ],
            example: {
                title: qsTr("Pin three corners and move the fourth"),
                steps: [
                    qsTr("Place a handle on each corner you want to stay put."),
                    qsTr("Place the fourth on the corner you want to move, and drag it."),
                    qsTr("Press Enter.")
                ]
            },
            tips: [ qsTr("Think of the handles as pins holding the picture down. What you do not pin is free to move.") ]
        },
        {
            tool: 30, title: qsTr("Warp"),
            summary: qsTr("Pushes pixels about with a brush, for reshaping rather than moving."),
            steps: [
                qsTr("Drag on the canvas to push pixels along with the brush."),
                qsTr("Choose the behaviour, size and strength in Tool Options."),
                qsTr("Press Enter to apply, Escape to cancel.")
            ],
            example: {
                title: qsTr("Take a small crease out of a fabric edge"),
                steps: [
                    qsTr("Choose a large brush and a low strength."),
                    qsTr("Nudge the edge back into line with several small strokes."),
                    qsTr("Press Enter when the line looks right.")
                ]
            },
            tips: [ qsTr("Warp is easy to overdo. Stand back from the screen before you commit it.") ]
        }
    ]

    // ---- everything that is not a tool ----
    readonly property var guideSections: [
        {
            title: qsTr("Getting started"),
            topics: [
                {
                    title: qsTr("Opening and creating pictures"),
                    summary: qsTr("How work gets into the program, and what the tabs across the top of the canvas are."),
                    steps: [
                        qsTr("Choose File → Open for PSD, PSB, PNG, JPEG, WebP, TIFF, BMP, OpenEXR or supported camera RAW files including DNG."),
                        qsTr("Large files show their name, the current step and elapsed time in the middle of the canvas. Wait for the card to close before editing."),
                        qsTr("Choose File → New Image for an empty document with screen and print presets, or File → Generate Image for an image from a prompt."),
                        qsTr("Open as Layers brings a file into the picture you already have, as layers."),
                        qsTr("Every open document gets a tab. Ctrl+Tab steps through them.")
                    ],
                    example: {
                        title: qsTr("Start a composite from two photographs"),
                        steps: [
                            qsTr("Open the first photograph."),
                            qsTr("Choose File then Open as Layers and pick the second."),
                            qsTr("It arrives as a layer on top, ready to mask or move.")
                        ]
                    },
                    tips: [ qsTr("Drop a file onto the canvas to open it. Press F1 for the active tool or Ctrl+F to search this manual. Help → Local AI Guide explains the AI tools.") ]
                },
                {
                    title: qsTr("Opening large files"),
                    keywords: qsTr("maximum file size largest limit dimensions pixels PSD PSB loading wait progress memory"),
                    summary: qsTr("The size on disk is only part of the picture. Pixel dimensions, layers, masks, memory and free scratch space all affect what will fit."),
                    steps: [
                        qsTr("Choose File → Open. For slower files, the moving bar shows activity. The clock counts minutes and seconds since opening began."),
                        qsTr("While Cancel is visible, click it or press Escape to stop at a safe point. A decoder may need to finish its current step. Your existing tabs stay open."),
                        qsTr("A flat image can be up to 100,000 pixels on either side with at most 268,435,456 pixels in total. Some formats have lower limits."),
                        qsTr("PSD allows 30,000 pixels on either side and PSB allows 300,000. The CPU canvas preview still needs to fit within 268,435,456 pixels."),
                        qsTr("Close unused documents and check memory and scratch space in Preferences. If the image exceeds a dimension limit, make a smaller copy in the source program.")
                    ],
                    example: {
                        title: qsTr("Check the pixel count"),
                        steps: [
                            qsTr("Multiply width by height. A 16,384 × 16,384 PNG is right at the limit. One full layer of float pixels takes 4 GiB before the preview and other buffers."),
                            qsTr("A 40,000 × 2,000 panorama is only 80 million pixels. Choose PSB to keep its layers at this width.")
                        ]
                    },
                    tips: [ qsTr("RAW shows progress in its own preview. The developed image has the same pixel limits as a flat image.") ]
                },
                {
                    title: qsTr("The workspace"),
                    summary: qsTr("Tools on the left, quick options above the canvas, and stacked panels on the right."),
                    steps: [
                        qsTr("Click a tool to open its options beside the toolbar. Scroll for more settings. Click the X to keep the tool active, or start using it on the canvas. Click the same tool to reopen its options."),
                        qsTr("Right-click or hold a grouped tool to open its flyout. More tools, the ellipsis, contains the remaining tools. The arrow at the top switches between one and two columns."),
                        qsTr("The pointer changes with the active tool. Right-click the canvas or press Shift+F10 with the canvas focused for tool options. Escape closes the menu. Press Escape again on the canvas to cancel the tool, clear the selection and return to Move."),
                        qsTr("While typing on the canvas, right-click to cut, copy, paste, select all, finish or cancel the text edit."),
                        qsTr("To keep settings in view while you work, choose Window > Tool Options or click the sliders at the right of the options bar. The panel and flyout share the same settings."),
                        qsTr("The Color panel edits the foreground or background swatch. Click a swatch to choose its target, then drag in the color field or hue strip. Double-click a swatch for the detailed picker."),
                        qsTr("Character and Paragraph share the upper dock with Color. Use their side-rail icons, the Type or Window menu, or the tab strip's More panels arrow. These panels edit the selected text layer or set defaults for new text."),
                        qsTr("Libraries contains the local brushes, patterns, gradients and swatches. Adjustments creates editable adjustment layers."),
                        qsTr("Drag a panel tab onto another group to dock it, along its header to reorder it, or over the canvas to float it. The panel ellipsis also offers Float, Dock, group movement and tab ordering."),
                        qsTr("Move a floating window by its title bar. Drop another panel on it to add a tab or in the bottom strip to split the window. Closing the window docks all its tabs again."),
                        qsTr("Click Basic, Photography, Painting or Typography across the top of the window. The underline marks the active workspace. You can also use Window > Workspace."),
                        qsTr("Use the grid icon near the top-right corner to open a saved workspace, reset the current layout, save your own arrangement or manage saved layouts."),
                        qsTr("Layers, Channels, Paths, History, Actions and Layer Comps share the lower panel. Navigator, Histogram and Info open from the narrow icon rail.")
                    ],
                    example: { title: qsTr("Restore the working layout"), steps: [qsTr("Window > Workspace > Reset restores the selected workspace's saved layout. Save Current Layout offers Replace when you use an existing custom name. Window > Reset Layout returns to Basic. Your last working arrangement is remembered between sessions.")] },
                    tips: [qsTr("Tab hides the editing chrome; Shift+Tab hides the right panels. Window also opens individual panels.")]
                },
                {
                    title: qsTr("Moving around the canvas"),
                    summary: qsTr("Zooming, panning and finding your way in a large picture."),
                    steps: [
                        qsTr("The mouse wheel zooms in and out about the pointer."),
                        qsTr("Hold Space and drag to pan, whichever tool you are using."),
                        qsTr("Ctrl+0 fits the picture to the window; Ctrl+1 shows it at actual size."),
                        qsTr("Open Navigator from the arrow icon beside the right panels to see where you are in the whole picture.")
                    ],
                    example: {
                        title: qsTr("Retouch a detail then check the whole frame"),
                        steps: [
                            qsTr("Wheel in to 200 per cent over the detail and work on it."),
                            qsTr("Press Ctrl+0 to see the whole picture and judge the result."),
                            qsTr("Wheel back in and carry on.")
                        ]
                    },
                    tips: [ qsTr("Tab hides the panels so the picture has the whole window. Press it again to bring them back.") ]
                },
                {
                    title: qsTr("Saving and exporting"),
                    summary: qsTr("Saving keeps your layers. Exporting makes a picture for someone else."),
                    steps: [
                        qsTr("To reuse an outline later, choose Select → Save Selection before saving the document. Select → Load Selection brings it back after reopening."),
                        qsTr("Ctrl+S saves the working document as PSD or PSB. OmaImage warns you if an effect cannot stay editable."),
                        qsTr("Ctrl+Alt+Shift+W exports a copy as PNG, JPEG, WebP, TIFF, OpenEXR or layered PSD."),
                        qsTr("Save Copy writes a PSD or PSB copy without changing the document you are working on.")
                    ],
                    example: {
                        title: qsTr("Finish a picture for a website"),
                        steps: [
                            qsTr("Press Ctrl+S to keep the layered master."),
                            qsTr("Press Ctrl+Alt+Shift+W, choose JPEG, and set quality to about eighty."),
                            qsTr("Press Generate Preview to see the file size, then choose a destination.")
                        ]
                    },
                    tips: [ qsTr("Exporting never changes the document you are working on, and never overwrites its source file.") ]
                },
                {
                    title: qsTr("Undo, and changing your mind"),
                    summary: qsTr("Use Undo and Redo to revisit edits in the current session. Save a separate copy before replacing a file you may need later."),
                    steps: [
                        qsTr("Ctrl+Z steps back, Ctrl+Shift+Z steps forward again."),
                        qsTr("Click a step in the History panel to jump back to it."),
                        qsTr("Preferences sets how many steps are kept."),
                        qsTr("File then Revert reloads the file from disk and throws away this session.")
                    ],
                    example: {
                        title: qsTr("Compare two versions of an edit"),
                        steps: [
                            qsTr("Make the edit, then click a step or two back in the History panel."),
                            qsTr("Look at the difference."),
                            qsTr("Click the last step again to come forward.")
                        ]
                    },
                    tips: [ qsTr("Work on a duplicate layer for anything drastic. Then the original is one click away for good.") ]
                }
            ]
        },
        {
            title: qsTr("Local AI"),
            topics: [
                {
                    title: qsTr("Local AI tools"),
                    keywords: qsTr("offline artificial intelligence"),
                    summary: qsTr("Choose a tool by what you want to change. The bundled tools run on this computer without a login."),
                    steps: [
                        qsTr("Select → Object opens a mask preview. Click or draw a box with SAM 2.1 or SAM 3. For a description such as “red car”, install SAM 3 first."),
                        qsTr("Edit → AI Fill repairs a selection. For a brush stroke, choose Remove in the Heal group and turn on AI Fill."),
                        qsTr("Image → AI Upscale enlarges the whole picture. Image → AI Extend adds space at its edges. Choose AI Fill · LaMa to extend without a prompt."),
                        qsTr("File → Generate Image creates a document. Filter → Generate Image can add a layer. Filter → Edit with Prompt changes the visible image or a selection. These three need an image model such as FLUX.2 Klein 4B. See Local AI Setup."),
                        qsTr("Help → Local AI Setup lists installed tools and optional downloads. Clear the search to browse the guides for each task with Next.")
                    ],
                    example: {
                        title: qsTr("Remove a distraction from a photograph"),
                        steps: [
                            qsTr("Draw a box around it in Select → Object. Check the mask, then choose Apply."),
                            qsTr("Choose Edit → AI Fill. Inspect the preview and choose Apply to keep the repair on a new layer.")
                        ]
                    },
                    tips: [
                        qsTr("A custom program can send images and prompts elsewhere. The built-in selection, fill and upscale tools need no external program.")
                    ]
                },
                {
                    title: qsTr("Local AI Setup"),
                    keywords: qsTr("install model models flux klein flux.2 z-image zimage turbo server sd.cpp sdserver recipe recipes generate prompt sam3 sam 3 token download gpu"),
                    summary: qsTr("Add optional models. FLUX.2 Klein 4B and Z-Image Turbo make and change pictures from a prompt through a stable-diffusion.cpp image server. SAM 3 selects objects by description. Selection by click or box, AI Fill, AI Upscale and AI Extend with LaMa are already included."),
                    steps: [
                        qsTr("Open Help → Local AI Setup. The top panel lists the included tools. Below it are SAM 3 and Image generation."),
                        qsTr("To make or change pictures with a prompt, look under Image generation. FLUX.2 Klein 4B generates, edits and extends. Z-Image Turbo generates. OmaImage talks to a stable-diffusion.cpp server, which owns the model files and the graphics processing."),
                        qsTr("Open Preferences and set the Server address, for example http://192.168.1.10:8080, plus the server token if it needs one. To run a server on this computer instead, turn on the local server option and point it at your sd-server command and model folder."),
                        qsTr("Choose Refresh to check progress. When the model shows Installed, use File → Generate Image, Filter → Edit with Prompt or Image → AI Extend."),
                        qsTr("To select objects by description, choose Set Up SAM 3, then Open SAM 3 Page. Sign in, review the model terms and request access."),
                        qsTr("Once approved, use a saved login or create a read token for facebook/sam3 and paste it into the masked field. OmaImage does not save it."),
                        qsTr("Choose Download and Install. Keep OmaImage open until setup finishes. Use Verify to check an installed model offline.")
                    ],
                    example: {
                        title: qsTr("Point OmaImage at an sd.cpp server"),
                        steps: [
                            qsTr("Start your stable-diffusion.cpp server and note its address, for example http://192.168.1.10:8080."),
                            qsTr("In Preferences, paste the address into Server address and the token if the server requires one. Choose OK."),
                            qsTr("Open Help → Local AI Setup and choose Refresh. The server's models appear and File → Generate Image is ready.")
                        ]
                    },
                    tips: [
                        qsTr("No models under Image generation? Set the Server address in Preferences, check the address and token, then choose Refresh. The models come from the server, not from OmaImage."),
                        qsTr("Already have the SAM 3 files? In Set Up SAM 3 click Choose Folder, select your approved model files and choose Install from Folder. The runtime may still need a download."),
                        qsTr("The first empty launch offers setup. Continue to Editor skips downloads. The terminal command omaimage --setup-ai opens this dialog."),
                        qsTr("You can skip setup and return to it later from Help or Performance preferences.")
                    ]
                },
                {
                    title: qsTr("Local AI selection"),
                    keywords: qsTr("sam3 sam2 sam 3 sam 2.1 select object by text subject people sky animal refine edge mask"),
                    summary: qsTr("Select objects on this computer. Cyan shows the area you are editing. Amber shows other areas that will stay selected."),
                    steps: [
                        qsTr("Open Select and choose Subject, People, Animal or Sky. Choose Object to start with a blank mask."),
                        qsTr("With SAM 3, type a short description like red car in Select by text and press Enter. Find objects replaces the active area with the matches."),
                        qsTr("Click inside an object or draw a box around it. Right-click to exclude a detail."),
                        qsTr("Choose + Add area and select the next object. Click an area number to edit it. A new box replaces just that area."),
                        qsTr("Use Object brush to find an outline or Paint mask to add coverage exactly where you paint. Right-drag to remove it."),
                        qsTr("SAM 3 refines edges automatically. In View, choose On black, On white or Mask and scroll in to check the outline."),
                        qsTr("Check View > Delete mask. White shows what Delete and AI Fill cover after Apply. The default 2 px margin helps clear object edges. Set Delete margin to 0 px for the exact selection."),
                        qsTr("Brush across hair or fur with Refine brush. Right-drag to remove that extra refinement. Fine detail sets the edge radius for the whole active area."),
                        qsTr("Try Shift edge at −0.5 px to trim a fringe. Feather softens the edge. Reset edges restores the original outline and keeps your paint."),
                        qsTr("Apply combines all areas into one selection. Ctrl+Z undoes the last change.")
                    ],
                    example: {
                        title: qsTr("Select a pet and its toy"),
                        steps: [
                            qsTr("Choose Select → Animal. If the pet is missed, draw a box around it."),
                            qsTr("Choose + Add area and draw a box around the toy. The pet stays selected in amber."),
                            qsTr("Scroll in to check the outline. Use Paint mask for small corrections and Apply when ready.")
                        ]
                    },
                    tips: [
                        qsTr("Already clicked Apply? Reopen Select → Object and turn on Keep current selection to add more."),
                        qsTr("If SAM 3 is unavailable, use SAM 2.1 for clicks and boxes. Text selection needs SAM 3."),
                        qsTr("Remove area deletes the active area. Ctrl+Z restores it. After Apply, Ctrl+Z restores the previous document selection."),
                        qsTr("Sky starts with smooth blue or light grey areas near the top. If it misses a sunset, click inside the sky."),
                        qsTr("Middle-drag to pan. Fit shows the whole image. Escape discards the draft.")
                    ]
                },
                {
                    title: qsTr("AI Fill"),
                    keywords: qsTr("remove object inpaint inpainting gray fringe delete backspace"),
                    summary: qsTr("Remove an object and rebuild the selected background on a separate layer. The included LaMa model works offline."),
                    steps: [
                        qsTr("Select the object and any shadow you want to remove. In Select → Object, inspect View → Delete mask before you click Apply. A marquee or lasso works too."),
                        qsTr("Choose Edit → AI Fill with the selection active. You can skip Delete and preserve the original layer. If you already pressed Delete, keep the selection and fill the hole directly."),
                        qsTr("Compare Before and After. LaMa starts automatically. Try Texture for a small patch of repeating detail."),
                        qsTr("To show the model more of the surroundings, turn off Auto, set Context to 8–512 px and click Recalculate. Context leaves the repair boundary unchanged."),
                        qsTr("Choose Apply to create an AI Fill layer. To try again, press Ctrl+Z before deselecting. Once you are happy with the repair, press Ctrl+D to hide the outline and inspect the edge.")
                    ],
                    example: {
                        title: qsTr("Avoid a grey rim around a removed object"),
                        steps: [
                            qsTr("Check the white coverage in Delete mask. The default 2 px Delete margin includes mixed edge colours. Increase it up to 8 px for a remaining rim, or reduce it near a detail you want to keep."),
                            qsTr("Apply the selection once. Delete and AI Fill share the same margin, so there is no need to grow the mask a second time.")
                        ]
                    },
                    tips: [
                        qsTr("The margin applies to eligible AI objects. Painted corrections, feathered or inverted areas, Sky and any earlier selection you kept retain their original coverage."),
                        qsTr("Leave visible background around the subject. If the scene is complex, try several smaller repairs. Cancel discards the preview.")
                    ]
                },
                {
                    title: qsTr("AI Upscale"),
                    summary: qsTr("Enlarge the whole document locally with Nomos8k. Ctrl+Z restores its previous size and layers."),
                    steps: [
                        qsTr("Choose Image → AI Upscale. Pick 2× or 4× and check the result size."),
                        qsTr("Click the thumbnail to inspect a detail. Drag the divider to compare the two sides."),
                        qsTr("Lower Strength for a softer result. Check faces and text carefully because AI can invent detail."),
                        qsTr("Click Apply. Stop interrupts processing. Escape closes the dialog.")
                    ],
                    example: {
                        title: qsTr("Enlarge a small photo for printing"),
                        steps: [
                            qsTr("Choose 2× to turn a 1500 × 1000 photo into 3000 × 2000 pixels."),
                            qsTr("Check the eyes and hair, apply the result and choose Save As to keep the original file.")
                        ]
                    },
                    tips: [
                        qsTr("On layered images the AI result appears above the resized layers. If the picture has transparency, hide the AI result and show Source layers to edit the originals."),
                        qsTr("The maximum original size is 32 megapixels for 2× or 8 megapixels for 4×.")
                    ]
                },
                {
                    title: qsTr("Generate Image"),
                    keywords: qsTr("generation text to image zimage flux"),
                    summary: qsTr("Create a picture from a prompt with a local model. Generation uses the prompt and size. Use Edit with Prompt when you want the model to see your photo."),
                    steps: [
                        qsTr("Choose File → Generate Image to start a new picture. With a document open, Filter → Generate Image starts on New layer · Current canvas."),
                        qsTr("Choose FLUX.2 Klein 4B or Z-Image Turbo. If the model shows Download, check the size, choose Install and wait until it is ready."),
                        qsTr("Choose the destination and size. Describe the subject, surroundings and light in up to 4,096 characters."),
                        qsTr("Choose Preview or press Ctrl+Enter. Try Again requests another variation. Stop cancels the running job."),
                        qsTr("Choose Apply to open the new unsaved document or add the result as a layer. Use Save As to keep an editable PSD or PSB.")
                    ],
                    example: {
                        title: qsTr("Start a landscape"),
                        steps: [
                            qsTr("Choose File → Generate Image and a landscape size. Enter “Stone cottage in a green valley, low autumn sunlight, mist in the distance”."),
                            qsTr("Preview the result. If the framing works, choose Apply.")
                        ]
                    },
                    tips: [
                        qsTr("An installed model can still need more free GPU memory. Close other model jobs and choose Refresh.")
                    ]
                },
                {
                    title: qsTr("Edit with Prompt"),
                    keywords: qsTr("editing generative prompt selected area"),
                    summary: qsTr("Describe a change to your picture. OmaImage uses the visible image for context and clips the new layer to your selection."),
                    steps: [
                        qsTr("Make a selection to limit the edit. With no selection the change covers the whole canvas."),
                        qsTr("Choose Filter → Edit with Prompt. Select an editing model such as FLUX.2 Klein 4B."),
                        qsTr("Describe the change and press Ctrl+Enter for a preview. Choose Try Again for another result."),
                        qsTr("Choose Apply. Hide the new layer to compare it with the original or press Ctrl+Z to remove it.")
                    ],
                    example: {
                        title: qsTr("Change the colour of a door"),
                        steps: [
                            qsTr("In Select → Object, draw a box around the door. Check the outline and choose Apply."),
                            qsTr("Open Edit with Prompt and enter “Paint the door dark blue and keep its wood grain”. Preview the edges before applying.")
                        ]
                    },
                    tips: [
                        qsTr("Z-Image Turbo supports generation only."),
                        qsTr("Custom program runs a program you choose. It receives the prompt, full visible image and selection mask and may send them elsewhere. Choose a trusted program only.")
                    ]
                },
                {
                    title: qsTr("AI Extend"),
                    keywords: qsTr("outpainting outpaint expand canvas margins"),
                    summary: qsTr("Add space beyond the photo edges while keeping the original frame intact. The generated margins go on their own layer."),
                    steps: [
                        qsTr("Choose Image → AI Extend in a document without artboards."),
                        qsTr("Drag a blue edge handle, enter pixel amounts or choose a preset. The checkerboard marks the new area. Grow at least one side."),
                        qsTr("Choose AI Fill · LaMa for an offline extension on CPU or GPU. With a compatible FLUX model you can also describe what should continue beyond the photo."),
                        qsTr("Choose Preview. Inspect the joins, then click Apply. Ctrl+Z removes the new layer and restores the previous canvas size.")
                    ],
                    example: {
                        title: qsTr("Make space for a caption"),
                        steps: [
                            qsTr("Add 200 px on the right and leave the other edges at zero. Try LaMa first."),
                            qsTr("If a complex horizon breaks at the join, try a smaller extension or guide FLUX with a prompt.")
                        ]
                    },
                    tips: [
                        qsTr("The final image can contain up to 32 million pixels, with at most 32,768 pixels on each side."),
                        qsTr("To enlarge the existing details, use Image → AI Upscale. The Content-Aware Extend tool in the Heal group copies part of the picture within the canvas.")
                    ]
                },
                {
                    title: qsTr("Local AI troubleshooting"),
                    keywords: qsTr("preview greyed out grayed out hardware memory unavailable"),
                    summary: qsTr("Find out why a model is missing, Preview is disabled or a job cannot start."),
                    steps: [
                        qsTr("Open Help → Local AI Setup. Selection by click or box, LaMa and Nomos8k come with the app. Text prompts in Select → Object require an approved SAM 3 installation."),
                        qsTr("If a dialog asks for a program, check the model menu. Choose an installed local model. For object selection open Select → Object, and for removal use Edit → AI Fill."),
                        qsTr("Finish any text or filter edit and exit Quick Mask. Supply a prompt for generation or editing, a selection for AI Fill, or a positive margin for AI Extend."),
                        qsTr("For local image models, choose Edit → Preferences → Performance and set Acceleration to Automatic (GPU). Check the installation status and available GPU memory. Use Refresh after setup."),
                        qsTr("In a terminal run omaimage ai list --json to see availability and omaimage ai verify to check installed files and runtimes.")
                    ],
                    example: {
                        title: qsTr("The model is still downloading"),
                        steps: [
                            qsTr("Wait for Installed before previewing. If setup failed, check disk space and the message in the model manager, then retry.")
                        ]
                    },
                    tips: [
                        qsTr("Available models depend on your GPU, its drivers and the supported compute backend."),
                        qsTr("On CPU you can still select objects, use AI Fill, extend with LaMa and upscale. Local prompt generation and editing require a supported GPU.")
                    ]
                }
            ]
        },
        {
            title: qsTr("Selections and masks"),
            topics: [
                {
                    title: qsTr("Select and Mask"),
                    keywords: qsTr("refine selection matting hair halo fringe fur cleanup"),
                    summary: qsTr("Refine a selection against the actual layer before cutting out an object. Compare its edge on black and on white."),
                    steps: [
                        qsTr("Make a selection. Click the image thumbnail of one visible layer, leave Quick Mask and choose Select → Select and Mask (Ctrl+Alt+R)."),
                        qsTr("Paint Keep over missed areas and Remove over unwanted ones. Alt temporarily removes. Brush Refine edge along uncertain boundaries such as hair. Undo brush takes back your last mark."),
                        qsTr("Try a small Edge radius first. Smooth evens out bumps, Shift edge moves the boundary, Feather softens it and Contrast tightens it. Compare the result with Show original."),
                        qsTr("Choose Selection to keep working with the outline. Mask on current layer needs an unlocked layer without a mask. New layer with mask makes a raster copy with an editable mask and hides the original."),
                        qsTr("Click Apply to commit the result in one undo step.")
                    ],
                    example: {
                        title: qsTr("Cut out a portrait"),
                        steps: [
                            qsTr("Use On black and On white to check the hair. Mark only the uncertain strip with Refine edge, leaving clear subject and background areas."),
                            qsTr("If the old background colours the edge, try Edge colour cleanup. It selects New layer with mask so your source pixels stay intact.")
                        ]
                    },
                    tips: [
                        qsTr("Groups, clipping stacks and layers with imported Blend If ranges cannot be used here. Select the image thumbnail, even if you want to output a mask.")
                    ]
                },
                {
                    title: qsTr("Quick Mask"),
                    keywords: qsTr("overlay brush paint selection"),
                    summary: qsTr("Paint a selection as a temporary overlay. By default red covers the protected area."),
                    steps: [
                        qsTr("Press Q or choose Select → Edit in Quick Mask Mode. Choose a brush and zoom in on an edge."),
                        qsTr("Paint white to select more and black to protect more. Grey gives partial coverage. Select → Quick Mask Options changes the overlay colour, opacity and which side is highlighted."),
                        qsTr("Press Q again to turn the painted area back into a selection. Use Select → Save Selection if you want to keep it in your working file.")
                    ],
                    example: {
                        title: qsTr("Add a missed corner"),
                        steps: [
                            qsTr("Select the main object and press Q. Paint white over the red patch on the missing corner."),
                            qsTr("Paint black along any spill, then press Q to check the outline.")
                        ]
                    },
                    tips: [
                        qsTr("Leave Quick Mask before using Magic Wand or Select and Mask.")
                    ]
                },
                {
                    title: qsTr("Save and load selections"),
                    keywords: qsTr("save selection load selection channels restore reopen alpha"),
                    summary: qsTr("An active selection is temporary. Save it as a channel to use it again after closing a PSD or PSB."),
                    steps: [
                        qsTr("Make the selection and choose Select → Save Selection. Look for the new entry in Channels. Its eye toggles a coloured overlay."),
                        qsTr("Save the working document as PSD or PSB. A flat export such as JPEG does not keep the channel."),
                        qsTr("After reopening, choose Select → Load Selection, pick the channel and choose OK. With no active selection it becomes a new selection."),
                        qsTr("If another selection is active you can replace it, add to it, subtract from it or keep just the intersection.")
                    ],
                    example: {
                        title: qsTr("Keep a cut-out for later"),
                        steps: [
                            qsTr("Refine a subject, choose Select → Save Selection and save the PSD. Press Ctrl+D to deselect."),
                            qsTr("Choose Select → Load Selection to bring the outline back when you want to adjust the same subject again.")
                        ]
                    },
                    tips: [
                        qsTr("Showing the channel overlay alone does not load a selection. Use Load Selection before editing the selected pixels.")
                    ]
                },
                {
                    title: qsTr("Color Range and similar colours"),
                    keywords: qsTr("colour range tolerance fuzziness grow by color similar colors"),
                    summary: qsTr("Select a range of colours anywhere in a picture, or extend an existing selection by colour."),
                    steps: [
                        qsTr("Choose Select → Color Range and click a colour in the image preview. Shift-click to include another shade or Alt-click to exclude one. Fuzziness controls the transition."),
                        qsTr("Check the mask preview. Choose Replace, Add, Subtract or Intersect to combine the range with the current selection. Choose Apply."),
                        qsTr("To extend a selection into nearby matching pixels use Select → Grow by Color. Select → Similar Colors finds matches even in disconnected areas.")
                    ],
                    example: {
                        title: qsTr("Select lettering of one colour"),
                        steps: [
                            qsTr("Sample a letter, then Shift-click another shade at its edge. Reduce Fuzziness if the background is included."),
                            qsTr("Inspect the holes in letters such as O and A in the mask preview and click Apply.")
                        ]
                    },
                    tips: [
                        qsTr("To widen a selection by a fixed number of pixels, choose Select → Modify → Grow.")
                    ]
                },
                {
                    title: qsTr("Transform Selection"),
                    keywords: qsTr("move outline marching ants resize marquee"),
                    summary: qsTr("Move, resize or rotate the selection boundary while leaving the picture in place."),
                    steps: [
                        qsTr("With a selection active, leave Quick Mask and choose Select → Transform Selection."),
                        qsTr("Drag inside to move, drag a handle to scale or drag outside to rotate. Hold Alt to scale about the centre."),
                        qsTr("Press Enter to apply. Ctrl+Z undoes the change. Escape on the canvas cancels the preview, clears the selection and returns to Move.")
                    ],
                    example: {
                        title: qsTr("Reuse a circular selection"),
                        steps: [
                            qsTr("Make an ellipse around one object. Save the selection first if you want to keep its original position."),
                            qsTr("Choose Transform Selection, drag the outline onto the next object and press Enter.")
                        ]
                    },
                    tips: [
                        qsTr("Ctrl+T starts a normal Free Transform for the picture. Use the Select menu when you only want to adjust the boundary.")
                    ]
                }
            ]
        },
        {
            title: qsTr("Layers and effects"),
            topics: [
                {
                    title: qsTr("Working with layers"),
                    summary: qsTr("Layers stack up to make the picture. Each one can be moved, hidden, faded and blended."),
                    steps: [
                        qsTr("Ctrl+Shift+N adds a layer. Ctrl+J copies the selected pixels to a new layer, or duplicates selected layers when there is no pixel selection."),
                        qsTr("Drag layers in the panel to reorder them, or use Ctrl and the bracket keys."),
                        qsTr("Opacity fades the whole layer, including its styles. Fill fades the layer's content while keeping styles such as a shadow or stroke visible; set Fill to 0% to show just the styles."),
                        qsTr("Set Fill in the Layers panel beside the locks. Select several layers to change them together in one undo step. The blend mode decides how the layer mixes with what is below."),
                        qsTr("Ctrl+G groups the selected layers; Ctrl+Shift+G ungroups them."),
                        qsTr("Ctrl+E merges selected layers, merges down from one pixel layer, or rasterizes one group. Ctrl+Shift+E merges visible layers."),
                        qsTr("Ctrl+Alt+Shift+E stamps the visible result onto a new layer while keeping the originals.")
                    ],
                    example: {
                        title: qsTr("Build a simple composite"),
                        steps: [
                            qsTr("Put the background photograph at the bottom."),
                            qsTr("Add the subject above it and give it a layer mask."),
                            qsTr("Choose Layer → New Adjustment Layer to adjust the composite beneath it.")
                        ]
                    },
                    tips: [
                        qsTr("Right-click a layer to rename, duplicate, arrange or delete it. Right-click one of several selected layers to keep the set together for grouping, alignment or merging."),
                        qsTr("Right-click a mask thumbnail, Smart Filters heading or individual effect for its own commands. Right-click empty space in the layer list to create a layer."),
                        qsTr("Colour labels and the search box at the top of the Layers panel make a long stack manageable."),
                        qsTr("Select several layers with Ctrl or Shift and align or distribute them together.")
                    ]
                },
                {
                    title: qsTr("Clipping masks"),
                    summary: qsTr("Use a lower layer's transparency to shape the layers above it, including text filled with an image."),
                    steps: [
                        qsTr("Select the layer above your base and press Ctrl+Alt+G, or Alt-click its lower boundary in the Layers panel."),
                        qsTr("The Clipping Mask group contains the base and its clipped layers. The base name is underlined and clipped layers have an arrow."),
                        qsTr("Paint or move the base, edit its mask, opacity or blend mode, and the clipped result updates."),
                        qsTr("Press Ctrl+Alt+G again to release the selected layer and any clipped layers above it. Move the group to reorder the whole stack.")
                    ],
                    example: {
                        title: qsTr("Fill text with a photograph"),
                        steps: [
                            qsTr("Put a photo layer directly above a text layer. Select the photo and press Ctrl+Alt+G."),
                            qsTr("Move the photo to frame it inside the letters. You can still edit the words on the text layer.")
                        ]
                    },
                    tips: [ qsTr("Set pass-through groups to Normal before clipping. Group the complete clipping stack using its Clipping Mask group.") ]
                },
                {
                    title: qsTr("Layer masks"),
                    summary: qsTr("A mask hides part of a layer without deleting anything."),
                    steps: [
                        qsTr("Add a mask from the button at the foot of the Layers panel."),
                        qsTr("Paint black on the mask to hide, white to bring back, grey for partly there."),
                        qsTr("Click the mask thumbnail to paint on the mask, the layer thumbnail to paint on the layer.")
                    ],
                    example: {
                        title: qsTr("Blend a new sky into a photograph"),
                        steps: [
                            qsTr("Put the new sky above the photograph and add a mask."),
                            qsTr("Drag a black to white gradient down the mask from the top."),
                            qsTr("Paint by hand where the horizon needs tidying.")
                        ]
                    },
                    tips: [ qsTr("If the mask has gone wrong, fill it with white and start again. The layer underneath is untouched.") ]
                },
                {
                    title: qsTr("Adjustment and fill layers"),
                    summary: qsTr("Adjustment layers change the composite below them while keeping the source layers editable."),
                    steps: [
                        qsTr("Choose Layer → New Adjustment Layer, then an adjustment such as Levels or Curves."),
                        qsTr("It affects every layer below it in the stack."),
                        qsTr("Double-click it to change its settings later."),
                        qsTr("Paint on its mask to limit where it applies. A selection becomes the initial mask; otherwise it starts white.")
                    ],
                    example: {
                        title: qsTr("Grade a picture without touching it"),
                        steps: [
                            qsTr("Add a Curves adjustment layer above the photograph."),
                            qsTr("Shape the curve until the picture looks right."),
                            qsTr("Lower its opacity if the effect is too strong.")
                        ]
                    },
                    tips: [ qsTr("Ctrl+Alt+G clips an adjustment to the layer below. Cancel in its settings discards the parameter preview and keeps the layer."), qsTr("Save keeps supported adjustments as editable adjustment layers. If a setting cannot be saved, keep the document open and resolve the reported feature."), qsTr("A fill layer carries its colour, gradient or pattern as an editable style, so the fill can be changed later.") ]
                },
                {
                    title: qsTr("Missing fonts"),
                    keywords: qsTr("substitute type missing font use replacement font text editable"),
                    summary: qsTr("Choose an installed replacement to keep imported type editable, or keep the saved appearance while you look for the original font."),
                    steps: [
                        qsTr("Open the PSD or PSB. In Missing Fonts choose a missing face and check which layers use it. You can return later through Type → Font Manager."),
                        qsTr("Preview an installed family and style. Suggest Font restores the suggested match. If you installed a font outside OmaImage, click Refresh."),
                        qsTr("Choose Use Replacement Font. It replaces every use of this missing face in this document, including individual characters. Unlock affected layers and parent groups first."),
                        qsTr("Check line breaks and spacing. Press T and click the text to edit it. Save as PSD or PSB to keep it editable.")
                    ],
                    example: {
                        title: qsTr("Change a headline"),
                        steps: [
                            qsTr("If you need the original appearance for comparison, choose Keep Appearance and inspect the page."),
                            qsTr("Return to Font Manager, choose a replacement and check the headline at full size. Ctrl+Z reverses one replacement.")
                        ]
                    },
                    tips: [
                        qsTr("Flattened lettering and unsupported type layouts have no editable font to replace.")
                    ]
                },
                {
                    title: qsTr("Smart Objects and Smart Filters"),
                    keywords: qsTr("place linked embedded relink edit contents filter mask"),
                    summary: qsTr("Keep a source editable while you transform it or apply filters. Embedded artwork travels in the working file. Linked artwork refers to an external file."),
                    steps: [
                        qsTr("Use File → Place Embedded or File → Place Linked. For artwork already in the document, choose Layer → Smart Objects → Convert to Smart Object."),
                        qsTr("Double-click the object thumbnail to edit the source. Save embedded contents to update the parent and shared copies. If a linked source moves, choose Layer → Smart Objects → Relink to File."),
                        qsTr("To start with an ordinary layer, choose Filter → Convert for Smart Filters. Apply a filter such as Gaussian Blur, then double-click its row in Layers to change the settings."),
                        qsTr("A selection when you add the first filter supplies the shared filter mask. Select its mask row and paint black to hide the filters or white to reveal them.")
                    ],
                    example: {
                        title: qsTr("Make two versions of a logo"),
                        steps: [
                            qsTr("Place the logo as an embedded object. Use New Smart Object via Copy in Layer → Smart Objects for an independent version."),
                            qsTr("Double-click the new thumbnail, change the contents and save. Check that the first logo is unchanged.")
                        ]
                    },
                    tips: [
                        qsTr("An ordinary duplicate shares the source. Open a linked object with care. Saving changes to the external file can affect other documents.")
                    ]
                },
                {
                    title: qsTr("Fill, Opacity and Blend If"),
                    keywords: qsTr("layer fill opacity blending ranges split sliders"),
                    summary: qsTr("Control the strength of a layer, keep only its styles or reveal details according to brightness or colour."),
                    steps: [
                        qsTr("Select the layer in Layers. Opacity fades the content and its styles together. Fill reduces the content and can leave a stroke or shadow visible."),
                        qsTr("Choose Layer → Layer Style → Blend If. Choose Gray or a colour channel. This Layer tests the selected layer. Underlying Layer tests what lies behind it."),
                        qsTr("Adjust the black or white transition. Separate the upper and lower handles for a softer fade. Check the canvas and choose Apply.")
                    ],
                    example: {
                        title: qsTr("Put an outline over a photograph"),
                        steps: [
                            qsTr("Give a text layer a stroke. Reduce Fill to zero to hide the solid letters while retaining the stroke."),
                            qsTr("Lower Opacity if the outline is too strong.")
                        ]
                    },
                    tips: [
                        qsTr("Reset to Default in Blend If resets all four channels. Cancel discards the preview.")
                    ]
                },
                {
                    title: qsTr("Layer styles"),
                    summary: qsTr("Shadows, glows, strokes and overlays that follow the shape of the layer and stay editable."),
                    steps: [
                        qsTr("Choose a style from the Layer menu, or the style button in the Layers panel."),
                        qsTr("Drag the Layer Style title bar to uncover the part of the canvas you want to see. The preview updates as you adjust the effect."),
                        qsTr("Supported styles stay editable in PSD and PSB. Save reports a style or combination it cannot represent.")
                    ],
                    example: {
                        title: qsTr("Lift a title off a busy photograph"),
                        steps: [
                            qsTr("Add text, then give it a Drop Shadow."),
                            qsTr("Add a thin Stroke in the same colour as the text."),
                            qsTr("Reduce the shadow opacity until it reads without shouting.")
                        ]
                    },
                    tips: [ qsTr("Global Light keeps every shadow in the picture agreeing about where the light comes from.") ]
                }
            ]
        },
        {
            title: qsTr("Colour"),
            topics: [
                {
                    title: qsTr("How colour is handled"),
                    summary: qsTr("Everything is worked on as 32-bit floating point in a linear working space, and converted for display."),
                    steps: [
                        qsTr("Imported pictures are converted into the working space through their own profile."),
                        qsTr("What you see is the working picture through a display transform; the pixels are never baked."),
                        qsTr("View then Colour Management chooses the display and view transforms."),
                        qsTr("Export applies the output transform you choose, and attaches its profile.")
                    ],
                    example: {
                        title: qsTr("Check a picture will print sensibly"),
                        steps: [
                            qsTr("Choose View then Proof Setup and pick the printer profile."),
                            qsTr("Press Ctrl+Y to turn proofing on."),
                            qsTr("Press Ctrl+Shift+Y for the gamut warning to see what cannot be printed.")
                        ]
                    },
                    tips: [ qsTr("Working in float means highlights above white survive an edit and can be brought back.") ]
                },
                {
                    title: qsTr("Brushes, patterns and gradients"),
                    keywords: qsTr("library libraries import abr brush tip presets resources"),
                    summary: qsTr("Add resources from files and reuse them in your pictures."),
                    steps: [
                        qsTr("Choose Window → Libraries, then Brushes, Patterns or Gradients. Use the search field to narrow a long list."),
                        qsTr("Click the plus button or drop a compatible file onto the panel. Brushes include GBR, GIH, VBR and ABR files. Patterns accept PAT and common images. Gradients accept GGR or SVG files."),
                        qsTr("Click a brush tip to use it. For a pattern, choose Bucket Fill and set Fill to Pattern. For a gradient, select a preset and use the Gradient tool.")
                    ],
                    example: {
                        title: qsTr("Fill a shape with a photograph"),
                        steps: [
                            qsTr("Import a small image in Patterns and click the new tile. Make a selection on a pixel layer."),
                            qsTr("Choose Bucket Fill, set Fill to Pattern and click inside the selection.")
                        ]
                    },
                    tips: [
                        qsTr("Imported entries stay in your user library between launches. The bin removes a custom entry from the library.")
                    ]
                },
                {
                    title: qsTr("Swatches and palettes"),
                    summary: qsTr("Keeping the colours a job needs where you can reach them."),
                    steps: [
                        qsTr("The Swatches panel holds palettes of named colours."),
                        qsTr("Click a swatch to make it the foreground colour."),
                        qsTr("Recent colours are remembered for you as you work."),
                        qsTr("Add the current colour to a palette, or start a palette of your own.")
                    ],
                    example: {
                        title: qsTr("Keep to a brand palette"),
                        steps: [
                            qsTr("Make a new palette and name it for the client."),
                            qsTr("Pick each brand colour and add it, naming each one."),
                            qsTr("Work from the palette rather than from the colour picker.")
                        ]
                    },
                    tips: [ qsTr("X swaps the foreground and background colours; D puts them back to black and white.") ]
                }
            ]
        },
        {
            title: qsTr("Filters and adjustments"),
            topics: [
                {
                    title: qsTr("Light, Clarity / Dehaze and Grain"),
                    summary: qsTr("These Image → Adjustments commands change pixels on the selected layer."),
                    steps: [
                        qsTr("Duplicate the pixel layer first if you want to keep a clean original."),
                        qsTr("Use Light for exposure, contrast, highlights, shadows, whites and blacks together."),
                        qsTr("Use Clarity to change local contrast and Dehaze to reduce or add a veil of light. Radius sets the neighbourhood size."),
                        qsTr("Use Grain for texture. Adjust Amount, Size and Roughness, then change Seed to try another pattern.")
                    ],
                    example: {title: qsTr("Bring out texture in a landscape"), steps: [qsTr("Lower Highlights in Light, then increase Clarity a little. Use the split preview to check the skyline.")]},
                    tips: [qsTr("Use Vibrance for separate vibrance and saturation controls. Photo Filter adjusts Lab colour, density and luminosity preservation.")]
                },
                {
                    title: qsTr("Applying a filter"),
                    summary: qsTr("Every filter opens the same dialog, with a live preview and a before and after split."),
                    steps: [
                        qsTr("Choose one from the Filter menu, or choose Search Filters to search by name."),
                        qsTr("Adjust the settings; the canvas previews as you go."),
                        qsTr("Turn on the split view to compare with the original down a line."),
                        qsTr("Apply it, or turn on Smart to keep it editable on the layer.")
                    ],
                    example: {
                        title: qsTr("Sharpen for the web"),
                        steps: [
                            qsTr("Choose Filter, Search Filters, and type unsharp."),
                            qsTr("Set a small radius, about one, and raise the amount until edges just crisp up."),
                            qsTr("Use the split view to be sure you have not gone too far.")
                        ]
                    },
                    tips: [
                        qsTr("Ctrl+Alt+F repeats the last filter with the same settings."),
                        qsTr("A smart filter can be reopened and changed long afterwards; an applied one is baked in.")
                    ]
                },
                {
                    title: qsTr("Adjusting tone and colour"),
                    summary: qsTr("Levels, Curves, Hue and Saturation, and the other commands in Image > Adjustments."),
                    steps: [
                        qsTr("Ctrl+L opens Levels, Ctrl+M Curves, Ctrl+U Hue and Saturation."),
                        qsTr("Enable Smart in the adjustment dialog to keep that layer’s effect editable."),
                        qsTr("The Histogram panel shows what your changes are doing to the distribution.")
                    ],
                    example: {
                        title: qsTr("Rescue a flat photograph"),
                        steps: [
                            qsTr("Open Levels and bring the black and white points in to the ends of the histogram."),
                            qsTr("Open Curves and put a gentle S through the middle for contrast."),
                            qsTr("Lift saturation slightly if the colour has gone weak.")
                        ]
                    },
                    tips: [ qsTr("Watch the histogram for gaps appearing. That is the sign of an adjustment pushed too far.") ]
                }
            ]
        },
        {
            title: qsTr("Files and formats"),
            topics: [
                {
                    title: qsTr("RAW"),
                    keywords: qsTr("camera digital negative 3fr arw cr2 cr3 crw dcr dng erf fff iiq k25 kdc mef mos mrw nef nrw orf pef raf raw rw2 rwl sr2 srf srw x3f sigma"),
                    summary: qsTr("Develop a camera file as a Smart Object. Keep the original file for future adjustments."),
                    steps: [
                        qsTr("Use File → Open to choose your photo. The DNG files filter shows digital negatives in any filename case."),
                        qsTr("Adjust Basic, Curve and Mixer, then use Optics for lens corrections."),
                        qsTr("Drag a crop and set rotation on Crop. Click the preview on Detail to inspect sharpening and noise at native resolution."),
                        qsTr("On Masks, drag out a radial or linear adjustment. Choose New mask to add another region."),
                        qsTr("Choose Open or press Enter on the preview. Escape cancels. Double-click the Smart Object thumbnail later to change the development.")
                    ],
                    example: {title: qsTr("Darken a bright sky"), steps: [qsTr("Drag a linear mask from the top of the frame to the horizon. Reduce Exposure and use Show mask to inspect the transition.")]},
                    tips: [
                        qsTr("The RAW filter includes X3F. Support varies by camera and compression setting."),
                        qsTr("Save as PSD or PSB to keep the RAW layer editable. Keep the camera file for later adjustments. The saved document keeps its appearance while the original is offline.")
                    ]
                },
                {
                    title: qsTr("Photograph Stack"),
                    keywords: qsTr("align auto blend panorama focus photos"),
                    summary: qsTr("Align photographs, blend overlapping pictures, stitch a panorama or combine detail from several focus distances."),
                    steps: [
                        qsTr("Use File → Open as Layers to add photographs. Select 2 to 16 visible, unlocked top-level layers. Use Normal blending and release clipping masks. The top selected photograph sets the reference."),
                        qsTr("Choose Layer → Photograph Stack. Auto-Align Layers keeps the aligned results separate. Auto-Blend Layers combines pictures in their current positions, so align them first if needed."),
                        qsTr("Panorama aligns and stitches overlapping views. Focus Stack aligns the photos and blends areas with fine detail."),
                        qsTr("Inspect the seams at full size. The results include the effects and masks of the selected layers. The originals are hidden underneath. Ctrl+Z reverses the operation.")
                    ],
                    example: {
                        title: qsTr("Combine two focus distances"),
                        steps: [
                            qsTr("Open two photos of the same scene, one focused near and one far away. Select both layers and choose Focus Stack."),
                            qsTr("Inspect the transition between near and far subjects. Moving objects and noise can produce unwanted detail.")
                        ]
                    },
                    tips: [
                        qsTr("Use photographs with a shared viewpoint and visible texture in the overlap. A stack that must enlarge the canvas cannot run on a document with artboards.")
                    ]
                },
                {
                    title: qsTr("Puppet Warp, Perspective Warp and Content-Aware Scale"),
                    keywords: qsTr("transform photo straighten puppet warp perspective warp content aware scale"),
                    summary: qsTr("Reshape a photograph with pins, perspective planes or a change of proportions."),
                    steps: [
                        qsTr("Select one visible, unlocked top-level photograph. Choose the command in Edit → Transform."),
                        qsTr("In Puppet Warp, click to place anchors and drag other pins to move detail. Right-click a pin to remove it. In Perspective Warp, move the corners of one plane or two joined planes without crossing the edges."),
                        qsTr("In Content-Aware Scale, set each dimension between 50% and 150%. Check for distortion in fine detail."),
                        qsTr("Use Original to compare, Reset to start again and Apply to create a full-resolution pixel layer. The original stays hidden beneath it.")
                    ],
                    example: {
                        title: qsTr("Straighten a sign"),
                        steps: [
                            qsTr("Choose Perspective Warp and place the corners around the sign. Adjust its outline and compare with Original."),
                            qsTr("Apply and inspect the edges. Areas outside the target planes are transparent.")
                        ]
                    },
                    tips: [
                        qsTr("The preview is reduced in size. The final result can differ, especially when scaling. The pins and handles are temporary.")
                    ]
                },
                {
                    title: qsTr("Process a folder with Actions"),
                    summary: qsTr("Apply the same saved edits to a folder of images and write copies in a separate folder."),
                    steps: [
                        qsTr("In Window → Actions, choose Record new, make the edits, stop recording and save the named action."),
                        qsTr("Select it and choose Process folder. Set the input folder, destination, prefix, suffix and output format."),
                        qsTr("Choose Run batch and review the results. Cancel stops the current file and keeps finished copies.")
                    ],
                    example: {title: qsTr("Make resized copies"), steps: [qsTr("Record an Image Size change. Choose JPG and add a suffix such as -small.")]},
                    tips: [qsTr("Existing files are skipped. RAW files, links and nested folders are excluded.")]
                },
                {
                    title: qsTr("Which format to use"),
                    summary: qsTr("What each format keeps, and what it throws away."),
                    steps: [
                        qsTr("PSD is the main document format. PSB is available for large documents, within the writer's supported limits."),
                        qsTr("PNG keeps transparency and works well for lossless graphics and screenshots. WebP supports lossless or lossy compression."),
                        qsTr("JPEG is useful for sharing photographs online. It uses lossy compression and has no transparency."),
                        qsTr("TIFF and OpenEXR can store high precision. OpenEXR supports floating point values above white."),
                        qsTr("PSD and PSB store supported layers, masks, text, adjustments and Smart Objects."),
                        qsTr("This version cannot open XCF. Keep the original. In an editor that opens XCF, export a layered PSD and a reference PNG. Check the PSD against the PNG because text may become pixels.")
                    ],
                    example: {
                        title: qsTr("Deliver to a client who uses another editor"),
                        steps: [
                            qsTr("Save the layered document as PSD or PSB."),
                            qsTr("Use Export As if they need a different precision or output colour space."),
                            qsTr("Export a JPEG as well, so they can see what it should look like.")
                        ]
                    },
                    tips: [ qsTr("Keep the layered PSD or PSB alongside rendered exports. Check the reopened file in the receiving application.") ]
                },
                {
                    title: qsTr("Artboards and layer comps"),
                    keywords: qsTr("area design variants export as batch"),
                    summary: qsTr("Design several sizes in one file and export different arrangements of the layers."),
                    steps: [
                        qsTr("Choose Layer → New Artboard. Set a name, position, dimensions and background. Use Properties to adjust the board."),
                        qsTr("Open Window → Layer Comps to capture an arrangement. Choose the properties to remember and give it a name. Use Update to revise a saved comp."),
                        qsTr("In File → Export As, select a board under Area and a saved arrangement under Layer comp. These menus appear when the document contains boards or comps."),
                        qsTr("All artboards and All layer comps write numbered files to a folder. Combining them writes every pairing. Existing files are skipped.")
                    ],
                    example: {
                        title: qsTr("Export two layouts"),
                        steps: [
                            qsTr("Save one comp with a headline visible and a second with it hidden. Choose All layer comps and a fresh output folder."),
                            qsTr("Check both files. Preview shows only the first output.")
                        ]
                    },
                    tips: [
                        qsTr("Choose a board by name to export its full size if it extends beyond the canvas.")
                    ]
                },
                {
                    title: qsTr("Print Production"),
                    keywords: qsTr("separations spot ink print copy cmyk lab plates"),
                    summary: qsTr("Prepare a separate CMYK or Lab document, edit ink plates and save a print PDF."),
                    steps: [
                        qsTr("Finish pending edits, leave Quick Mask and choose File → Print Production. Choose CMYK or Lab and 8 or 16 bits. Use the print provider’s CMYK profile if available."),
                        qsTr("Create a print copy. This flattens visible layers onto white in a new document. The original stays open."),
                        qsTr("Use a selection to limit plate edits or define a spot ink. Check the coverage before filling a plate. With no selection a fill affects the whole plate."),
                        qsTr("Print PDF creates a CMYK page with named spot inks. Separate Plates writes a grayscale page for each process ink and spot ink.")
                    ],
                    example: {
                        title: qsTr("Check a spot colour"),
                        steps: [
                            qsTr("Select the logo on the print copy, give the spot ink a unique name and inspect its preview."),
                            qsTr("Use Separate Plates and check the logo on its own page. Black means full ink.")
                        ]
                    },
                    tips: [
                        qsTr("Save the working print copy as PSD to continue editing its plates. Send the PDF to your print service or print from a PDF viewer.")
                    ]
                },
                {
                    title: qsTr("Working with PSD"),
                    summary: qsTr("Open and save layered PSD and PSB files."),
                    steps: [
                        qsTr("Opening a supported PSD keeps layers, groups, masks, blend modes, opacity and the embedded profile."),
                        qsTr("Supported text, adjustments, styles and Smart Objects remain editable. Check imported appearance and any warnings before editing."),
                        qsTr("Export As starts with the open PSD or PSB’s precision and profile. If you change precision, use Generate Preview to check blending and adjustments."),
                        qsTr("For layered duotone files, choose Source profile and 8-bit integer. To change the colour space, merge a separate copy first."),
                        qsTr("Save refuses editable features it cannot represent. Export As can render unsupported effects, so check its messages before sharing the file.")
                    ],
                    example: {
                        title: qsTr("Hand a layered file to a colleague"),
                        steps: [
                            qsTr("Press Ctrl+Alt+Shift+W and choose PSD."),
                            qsTr("Choose a precision supported by their workflow. Integer output can clip values below black or above white."),
                            qsTr("Choose the output colour space you agreed with them.")
                        ]
                    },
                    tips: [ qsTr("PSD records which blend mode a layer uses but not the colour space it blends in, so a Multiply layer may recompose slightly differently elsewhere.") ]
                }
            ]
        },
        {
            title: qsTr("Automation and sharing"),
            topics: [
                {
                    title: qsTr("Terminal commands"),
                    keywords: qsTr("cli command line headless shell scripting"),
                    summary: qsTr("Run OmaImage’s local AI tools on saved files without opening the editor. Image commands write to a new file by default. They cannot see unsaved canvas changes."),
                    steps: [
                        qsTr("Run omaimage ai --help to list commands. Add --help to any command to see its options. For example, run omaimage ai select --help."),
                        qsTr("Use omaimage ai list for available tools and omaimage ai verify to check installed files. For optional models use omaimage ai install sam3, omaimage ai install flux or omaimage ai install z-image."),
                        qsTr("Use select to save a grayscale PNG mask and refine to adjust the edges. White selects and black protects. The mask must match the image size."),
                        qsTr("Use fill to rebuild a selection, remove for a brush stroke and upscale for 2× or 4× enlargement. Use generate to create an image, edit to change it by prompt and extend to add margins."),
                        qsTr("Use -i for an input and -o for a fresh output path. PSD and PSB keep layers. PNG and JPEG export the visible picture. Quote paths containing spaces.")
                    ],
                    example: {
                        title: qsTr("Save and reuse an object mask"),
                        steps: [
                            qsTr("omaimage ai select -i photo.jpg --text \"red car\" --removal-mask -o car.png"),
                            qsTr("omaimage ai fill -i photo.jpg --mask car.png -o repaired.psd"),
                            qsTr("The text example needs SAM 3. The removal mask already includes the margin. To use the bundled subject detector, run omaimage ai select subject -i photo.jpg --removal-mask -o car.png as the first step.")
                        ]
                    },
                    tips: [
                        qsTr("Add --json for a machine-readable result. Check the exit code and the ok field. An installation can be queued while the model is still downloading."),
                        qsTr("For the graphical setup window run omaimage --setup-ai. Keep access tokens out of shell arguments. SAM 3 can use an approved saved login.")
                    ]
                },
                {
                    title: qsTr("Agent skill"),
                    keywords: qsTr("agent integration skills setup skill.md"),
                    summary: qsTr("The bundled OmaImage skill teaches a local agent how to use the AI commands. It follows the installed version and uses saved documents."),
                    steps: [
                        qsTr("Run omaimage skill as your desktop user to see the guide and registration paths. The installer or the first normal editor launch links the guide to your account."),
                        qsTr("Run omaimage skill --link after adding a new agent, or to register before opening the editor. Existing custom skills named omaimage are preserved."),
                        qsTr("Start a new agent session so it can discover the guide. Use $omaimage if your agent supports that syntax."),
                        qsTr("Run omaimage skill --unlink to opt out or before uninstalling. This removes links pointing to this copy. Use --link to enable registration again.")
                    ],
                    example: {
                        title: qsTr("Check the agent setup"),
                        steps: [
                            qsTr("Start a new session and type “$omaimage list my local AI models and verify which ones are ready”."),
                            qsTr("Compare the result with omaimage ai list. The skill uses the same models as the editor.")
                        ]
                    },
                    tips: [
                        qsTr("For a script, omaimage skill --json lists the linked paths and any conflicts. An agent can keep its own copy in memory until restarted."),
                        qsTr("Local image processing and your agent’s data settings are separate. Check what the agent shares before giving it private files.")
                    ]
                },
                {
                    title: qsTr("Scripts and Plug-ins"),
                    keywords: qsTr("javascript plugin automation"),
                    summary: qsTr("Preview a JavaScript action before it changes the open document."),
                    steps: [
                        qsTr("Choose File → Scripts and Plug-ins. Enter a script or open a trusted .omajs or .js file."),
                        qsTr("Choose Preview Commands and inspect the proposed steps. If you changed the document or selected layer, preview again."),
                        qsTr("Choose Apply to run the steps on the active document. Ctrl+Z reverses the action. Save Plug-in stores the script in your profile.")
                    ],
                    example: {
                        title: qsTr("Make a layer copy"),
                        steps: [
                            qsTr("Select a layer and enter return [{op: \"duplicate\"}] in the script editor."),
                            qsTr("Preview the command. Choose Apply and check the Layers panel.")
                        ]
                    },
                    tips: [
                        qsTr("Scripts return OmaImage action commands. They run in a separate process with a read-only description of the document.")
                    ]
                },
                {
                    title: qsTr("Cloud Actions"),
                    keywords: qsTr("cloud webdav upload download https"),
                    summary: qsTr("Share a saved action with a WebDAV server you choose. The transfer contains action steps, which can include text and names."),
                    steps: [
                        qsTr("Record and save an action in Window → Actions. Choose File → Cloud Actions."),
                        qsTr("Enter the full HTTPS WebDAV file URL. If your server requires it, enter a bearer token. Closing the dialog clears the token."),
                        qsTr("Select the saved action and choose Upload Action. If that URL already has an action, use a new file URL."),
                        qsTr("Choose Download for Review to inspect a shared action. Check every step, then choose Apply on the intended document or cancel.")
                    ],
                    example: {
                        title: qsTr("Share a repeatable adjustment"),
                        steps: [
                            qsTr("Save an action that adjusts a photograph. Upload it to a new WebDAV file."),
                            qsTr("Download it for review, check the settings and try it on a copy of a second picture.")
                        ]
                    },
                    tips: [
                        qsTr("Use a server that supports conditional uploads. For a local batch job, choose Actions and process a folder without a server.")
                    ]
                },
                {
                    title: qsTr("Frame Timeline"),
                    keywords: qsTr("animate animation timeline webp playback"),
                    summary: qsTr("Turn top-level layers or layer comps into a looping WebP animation."),
                    steps: [
                        qsTr("Open Window → Frame Timeline. From Layers reads each top-level layer or group in isolation from bottom to top, including hidden layers. Use From Layer Comps for scenes that combine several layers."),
                        qsTr("Select a frame, enter its duration in milliseconds and choose Set. Reorder or duplicate frames, then click Play."),
                        qsTr("Save the .omaframes companion beside the PSD before switching documents. Open the same document first when you reload the timeline."),
                        qsTr("Choose Export WebP to write the animation. The timeline has its own Undo and Redo.")
                    ],
                    example: {
                        title: qsTr("Make a two-frame loop"),
                        steps: [
                            qsTr("Prepare two different top-level layers. Choose From Layers, set each duration to 500 ms and press Play."),
                            qsTr("Choose Export WebP. A sequence of identical frames can give a still image.")
                        ]
                    },
                    tips: [
                        qsTr("The companion stores references and timings. Keep the source document and frame layers so the timeline can find them again.")
                    ]
                }
            ]
        },
        {
            title: qsTr("Setting up"),
            topics: [
                {
                    title: qsTr("HDR Preview"),
                    keywords: qsTr("monitor high dynamic range HDR10 SDR"),
                    summary: qsTr("Inspect bright detail in a separate window on an HDR display. The editing canvas stays in SDR."),
                    steps: [
                        qsTr("Enable HDR for the display. Open a picture and choose View → HDR Preview."),
                        qsTr("Move the preview to the HDR screen. It follows changes to the active document. Press F11 to toggle full screen or Escape to close the preview.")
                    ],
                    example: {
                        title: qsTr("Check bright highlights"),
                        steps: [
                            qsTr("Open an HDR image such as an OpenEXR file. Compare bright clouds or reflections on the editing canvas and in the preview."),
                            qsTr("Adjust the image while watching the highlights in the separate window.")
                        ]
                    },
                    tips: [
                        qsTr("If the preview reports SDR, check the display and desktop HDR settings. The preview does not apply the editing canvas’s proof simulation.")
                    ]
                },
                {
                    title: qsTr("Memory, disk cache and graphics"),
                    keywords: qsTr("ram disk space cpu gpu performance preferences acceleration"),
                    summary: qsTr("Choose how much memory to use for image tiles, how to handle reusable files and when to use graphics acceleration."),
                    steps: [
                        qsTr("Open Edit → Preferences (Ctrl+K) and select Performance. Under Memory allocation, leave Allocation on Automatic or choose Custom to set the budget in MiB."),
                        qsTr("Check the space used under Disk cache. This holds reusable Smart Object and camera RAW images. Scratch folders hold temporary working data."),
                        qsTr("Under Graphics, set Acceleration to Automatic (GPU) for supported hardware or CPU only to disable graphics acceleration. Choose OK to save. Restart the editor for changes to interface rendering.")
                    ],
                    example: {
                        title: qsTr("Free space after a large edit"),
                        steps: [
                            qsTr("Save and close your documents. Close other OmaImage sessions. Choose Clear cache now in Performance."),
                            qsTr("Check the usage again. If anything is still needed, the message explains what is keeping it in use. Clearing the cache leaves your documents and live tiles alone.")
                        ]
                    },
                    tips: [
                        qsTr("The image memory budget excludes other uses such as undo and graphics. local image recipes need a compatible GPU. Check Help → Local AI Setup for model availability.")
                    ]
                },
                {
                    title: qsTr("Scratch folders"),
                    summary: qsTr("Choose where to store temporary image tiles when they exceed the memory budget."),
                    steps: [
                        qsTr("Open Preferences → Performance and choose Add scratch folder."),
                        qsTr("Add drives in priority order or reorder them using the arrows. Choose OK to apply.")
                    ],
                    example: {title: qsTr("Prefer a fast drive"), steps: [qsTr("Put an SSD folder first and a larger backup drive second. OmaImage tries the next folder if a write fails.")]},
                    tips: [qsTr("Keep drives connected while documents are open. Changing the order affects new writes. Clearing reusable cache leaves live tiles alone.")]
                },
                {
                    title: qsTr("Keyboard shortcuts"),
                    summary: qsTr("Check the keys assigned on this computer. Examples in the manual use the default shortcuts."),
                    steps: [
                        qsTr("Choose Edit → Keyboard Shortcuts or Edit → Preferences → Shortcuts. Ctrl+Alt+Shift+K opens the shortcuts page."),
                        qsTr("Find the action, press Change, then press the keys you want."),
                        qsTr("Check for conflicts. Assigning a key already in use can clear the other action’s binding."),
                        qsTr("Clear removes a binding, Default restores one and Reset all restores every default. Click OK to save, or Cancel to revert changes.")
                    ],
                    example: {
                        title: qsTr("Match the shortcuts you use elsewhere"),
                        steps: [
                            qsTr("Search for the action by name in the Shortcuts page."),
                            qsTr("Press Change and type the combination you are used to."),
                            qsTr("The menus update to show the new keys.")
                        ]
                    },
                    tips: [ qsTr("F1 opens the current tool page. Ctrl+F searches Help. Ctrl+Alt+F repeats the last filter. Ink, Open as Layers and Reset View start without shortcuts.") ]
                },
                {
                    title: qsTr("Pen and tablet"),
                    summary: qsTr("Making pressure behave the way your hand does."),
                    steps: [
                        qsTr("Open Preferences then Input."),
                        qsTr("Pressure response below one makes a light touch count for more; above one, for less."),
                        qsTr("Choose what pressure affects: size, opacity, both or nothing."),
                        qsTr("Set whether stroke smoothing is on when a session starts.")
                    ],
                    example: {
                        title: qsTr("Get a fuller line from a light hand"),
                        steps: [
                            qsTr("Set pressure response to about 0.6."),
                            qsTr("Set pressure to affect size and opacity."),
                            qsTr("Draw a test stroke and adjust from there.")
                        ]
                    },
                    tips: [ qsTr("Pressure curves, from the same page, shape the response in more detail than one number can.") ]
                },
                {
                    title: qsTr("Long operations"),
                    keywords: qsTr("loading progress busy wait large files opening time elapsed"),
                    summary: qsTr("What happens while the program is busy."),
                    steps: [
                        qsTr("The loading card appears in the centre of the canvas. Other operations, such as filters, show progress above the status bar."),
                        qsTr("When opening a large file, watch the moving bar and elapsed time. The step changes as the editor reads pixels or layers, converts colours and draws the canvas."),
                        qsTr("If the card has a Cancel button, click it or press Escape to stop that operation."),
                        qsTr("Steps without Cancel run to completion. Wait until the card closes before editing.")
                    ],
                    example: {
                        title: qsTr("Follow a large PSD or PSB file as it opens"),
                        steps: [
                            qsTr("Choose File → Open and select a layered PSD or PSB. The name tells you which file is being processed."),
                            qsTr("Compositing layers builds the combined picture. Drawing canvas prepares the view. The moving bar shows activity without estimating how much time is left.")
                        ]
                    },
                    tips: [ qsTr("The window keeps drawing while the engine works, so you can see what is happening.") ]
                },
                {
                    title: qsTr("Views, tabs and windows"),
                    summary: qsTr("Looking at the same picture in more than one way at once."),
                    steps: [
                        qsTr("Every tab remembers its own zoom, pan, rotation and mirror."),
                        qsTr("Ctrl+Tab and Ctrl+Shift+Tab step through the open documents."),
                        qsTr("Drag a tab to reorder it; right-click one for Close Others and the rest."),
                        qsTr("View then Split View puts a second view of the same picture beside the first."),
                        qsTr("View then New Reference Window opens one in a window of its own.")
                    ],
                    example: {
                        title: qsTr("Retouch closely while watching the whole frame"),
                        steps: [
                            qsTr("Choose Window, Split View."),
                            qsTr("Zoom the editing view right in on the detail."),
                            qsTr("Leave the reference view fitted to the whole picture and work with both in sight.")
                        ]
                    },
                    tips: [ qsTr("A reference view only looks. Drag pans it and the wheel zooms it; no tool touches it.") ]
                },
                {
                    title: qsTr("If something goes wrong"),
                    summary: qsTr("Work in progress is written aside as you go, and offered back after a crash."),
                    steps: [
                        qsTr("Open documents are checkpointed quietly while you are not busy."),
                        qsTr("If the program stops unexpectedly, the next start offers to restore them."),
                        qsTr("Unsaved documents are recovered too, and ask where to save."),
                        qsTr("File → Session Recovery lets you review available sessions. Check the restored document and save a separate copy before replacing any original.")
                    ],
                    example: {
                        title: qsTr("Come back after a crash"),
                        steps: [
                            qsTr("Start the program again."),
                            qsTr("Choose Restore in the dialog that appears."),
                            qsTr("Check the picture, then save it properly.")
                        ]
                    },
                    tips: [ qsTr("Save regularly with Ctrl+S. Unapplied AI previews can be lost. For model problems search this manual for Local AI troubleshooting.") ]
                }
            ]
        }
    ]

    // ---- one flat list the window can search and index ----
    readonly property var sections: {
        const out = []
        const tools = []
        for (const t of toolTopics) tools.push(t)
        out.push({ title: qsTr("Tools"), topics: tools })
        for (const s of guideSections) out.push(s)
        return out
    }

    // Every topic, flattened, each carrying its section for the list.
    readonly property var allTopics: {
        const out = []
        for (const s of sections)
            for (const t of s.topics)
                out.push({
                    section: s.title, title: t.title, summary: t.summary,
                    keywords: t.keywords || "",
                    steps: t.steps !== undefined ? t.steps : [],
                    example: t.example !== undefined ? t.example : null,
                    tips: t.tips !== undefined ? t.tips : [],
                    tool: t.tool !== undefined ? t.tool : -1
                })
        return out
    }

    // The index of the topic for a tool id, or -1.
    function topicForTool(tool) {
        for (let i = 0; i < allTopics.length; ++i)
            if (allTopics[i].tool === tool) return i
        return -1
    }

    // Everything a topic says, lower case, for the search box.
    function haystack(t) {
        let text = t.section + " " + t.title + " " + t.summary + " " + t.keywords
        for (const s of t.steps) text += " " + s
        for (const s of t.tips) text += " " + s
        if (t.example) {
            text += " " + t.example.title
            for (const s of t.example.steps) text += " " + s
        }
        return text.toLowerCase()
    }

    // Keep the book order when browsing. Search titles before the page text
    // so a mention in another tool's tips cannot hide the requested guide.
    function normalized(text) {
        return text.trim().toLowerCase().replace(/\s+/g, " ").replace(/colour/g, "color").replace(/grey/g, "gray")
    }
    readonly property var indexText: allTopics.map(t => normalized(haystack(t)))
    function containsTerms(text, words) {
        // Avoid matching "paint" for AI and "sample" for SAM.
        return words.every(w => w === "ai" ? /\bai\b/.test(text)
                              : w === "sam" ? /\bsam(?=\b|\d)/.test(text)
                              : text.includes(w))
    }
    function search(query) {
        const phrase = normalized(query)
        const words = phrase.split(" ")
        const exact = [], titles = [], keywords = [], phrases = [], body = []
        for (let i = 0; i < allTopics.length; ++i) {
            if (!phrase) { body.push(i); continue }
            const title = normalized(allTopics[i].title)
            if (title === phrase) exact.push(i)
            else if (containsTerms(title, words)) titles.push(i)
            else if (containsTerms(normalized(allTopics[i].keywords), words)) keywords.push(i)
            else if (containsTerms(indexText[i], words)) {
                if (indexText[i].includes(phrase)) phrases.push(i)
                else body.push(i)
            }
        }
        return exact.concat(titles, keywords, phrases, body)
    }
}
