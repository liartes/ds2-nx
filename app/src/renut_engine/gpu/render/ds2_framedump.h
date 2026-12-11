// ds2-nx (2026-11-22): the frame dump, first level. What Renut's renderer was asked to draw over several frames in a
// row, as text, without waiting for the GPU: every draw (shaders, targets, states, the textures it reads, a hash of the
// constants it uses and the used constants themselves once per hash), clear and resolve. Two frames of a still scene
// compared draw by draw tell whether the game asked for something else (the game's own logic) or for the same thing
// (then a picture that differs comes from how the port draws it: a race between the CPU and the GPU, or on the GPU).
//
// Asked for with ZL + ZR + Minus held for a second (ds2_render_mode.cpp, after ds2_framedump_delay_s), at
// ds2_framedump_at_s seconds after the first frame, or by a file dumps/request next to the game (looked at once a
// second). Written to dumps/<number>/frames.txt and constants.txt on the render thread once the frames are recorded.
//
// Second level (ds2_framedump_pixels, 2026-11-22): at every resolve of the recorded frames, what the source target holds
// in the resolved rect is copied into a readback buffer (no wait), and written raw to dumps/<number>/px/ with an index
// (pixels.txt) once the frames are done; tools/linux/framedump_pixels.py decodes and compares them frame by frame.
#pragma once

#include <cstdint>
#include <string>

namespace renut::gpu::framedump {

// Render thread, at every draw, clear and resolve: whether this frame is being recorded ('frame' =
// TextureFrameLocked()). Also starts and ends the recordings.
bool Recording(uint64_t frame);
// Render thread: one event of the current frame (one line, no newline).
void Line(std::string &&text);
// Render thread: the used constants of a hash, kept once (HaveConstants first: the text is made only when new).
bool HaveConstants(uint64_t hash);
void Constants(uint64_t hash, std::string &&text);
// ds2_framedump_back_s (2026-12-11): the dump looks back (every frame recorded into a ring; no pixels, no constants).
bool Back();
// Any thread: a recording asked for (it starts after ds2_framedump_delay_s).
void Request(const char *why);
// Render thread: the events recorded so far in the current frame (the index of the next one).
uint32_t FrameEvents();
// Render thread: the number of the recording that has just ended (once; 0 when none), for the pixel captures of the
// second level (draw.cpp, ds2_framedump_pixels), written into dumps/<number>/px/ once the GPU has made them.
uint32_t TakeFinished();
std::string Dir(uint32_t number);

}  // namespace renut::gpu::framedump
