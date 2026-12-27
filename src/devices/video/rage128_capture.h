// license:BSD-3-Clause
// copyright-holders:<author>
/*
    ATI Rage 128: capture of one 3D picture (local debugging aid, not for upstream)

    Compiled in only with RAGE128_CAPTURE defined in rage128.h, which adds a switch to the machine
    configuration menu.  With "3D capture" switched on there, the chip waits for the program to show a
    picture (a copy of what 3D drew, or a flip) and records everything that draws until it shows the next.
    Then the file is written into the snapshot folder and the capture ends; switch it off and on again for
    another.  A program that never shows a second picture is recorded from the switch going on to it going off.

    The file has VRAM and the registers from before the picture and from after it, just before it's
    shown, so it holds both what to send to a real card and what MAME drew.  Everything is recorded after
    it's been fetched: vertex buffers become inline vertices, and indirect buffers just their packets.
    pcipoke's tools/rage128_capture.py reads it.

    Version 2 is from when tiled surfaces got the layout a card has; before, tiles went row by row.

    The file is little-endian 32-bit words.  A header of eight (MAGIC, VERSION, vendor and device ID, VRAM size, 1 if it's
    a whole picture, draws, 0, 0), then records.  The first word has the kind in 31:28:

      REG      27:0 byte offset; mem_mask; data                  a register write from the host
      CREG     27:0 byte offset; data                            a register write from a packet
      VRAM     27:0 byte offset; mem_mask; data                  a write to VRAM from outside the chip, untiled and unswapped
      PACKET   27:0 dwords in the payload; header; payload       a Type 3 packet, but for the draws
      DRAW     27:0 dwords after the next; 1 if the vertices     a draw as 3D_RNDR_GEN_PRIM would have it: VC_FORMAT, VC_CNTL and
               came from a vertex buffer; the payload            the vertices, but with no limit on its length
      TEXTURE  27:0 dwords of data; card address; data           a texture level in system memory, before the draw that uses it, if
                                                                 it's new or has changed
      FRAME    27:0 number since the start; emulated time in us  the start of a vertical blank
      BLOCK    27:0 block number; dwords; data                   the state: see below
*/

#ifndef MAME_VIDEO_RAGE128_CAPTURE_H
#define MAME_VIDEO_RAGE128_CAPTURE_H

#pragma once

#include "emuopts.h"
#include "fileio.h"
#include "video.h"

#include "endianness.h"
#include "multibyte.h"

#include <algorithm>
#include <string>
#include <unordered_map>
#include <vector>


namespace rage128 {

class capture
{
public:
	enum : u32 { REG = 0, CREG = 1, VRAM = 2, PACKET = 3, DRAW = 4, TEXTURE = 5, FRAME = 6, BLOCK = 7 };

	// blocks: before the picture, and 16 higher after it.  REGS is the register file with the 2D engine's state
	// filled in.  MISC is destination tiled, source tiled, SET_MODE_24BPP and CRTC_OFFSET as latched.
	enum : u32 { REGS = 0, TEX_PALETTE = 1, MISC = 2, IMAGE = 3, AT_END = 16 };

	capture() { m_words.reserve(size_t(8) << 20); }

	bool full() const { return m_words.size() >= LIMIT; }
	u32 draws() const { return m_draws; }
	u32 megabytes() const { return u32(m_words.size() >> 18); }

	// Everything so far was only part of a picture: start again.  shown is set when a picture is just being shown;
	// what does it is returned, for again() after the new state.
	std::vector<u32> restart(bool shown)
	{
		std::vector<u32> last;
		if (shown)
			last.assign(m_words.begin() + m_mark, m_words.end());
		m_words.clear();
		m_textures.clear();
		m_mark = 0;
		m_draws = 0;
		m_shown = shown;
		return last;
	}
	void again(const std::vector<u32> &record)
	{
		m_mark = m_words.size();
		m_words.insert(m_words.end(), record.begin(), record.end());
	}

	// the next picture has been drawn, and nothing is missing from its start
	bool complete() const { return m_shown && m_draws; }

	// drops the record of the write or packet that's running
	void drop_last() { m_words.resize(m_mark); }

	void reg(u32 offset, u32 mask, u32 data) { start(REG, offset); put(mask); put(data); }
	void creg(u32 offset, u32 data) { start(CREG, offset); put(data); }
	void vram(u32 offset, u32 mask, u32 data) { start(VRAM, offset); put(mask); put(data); }
	void frame(u32 number, u32 time) { start(FRAME, number); put(time); }

	void packet(u32 header, const u32 *data, u32 count)
	{
		start(PACKET, count);
		put(header);
		m_words.insert(m_words.end(), data, data + count);
	}

	void draw(bool from_buffer, const std::vector<u32> &payload)
	{
		start(DRAW, u32(payload.size()));
		put(from_buffer ? 1 : 0);
		m_words.insert(m_words.end(), payload.begin(), payload.end());
		m_draws++;
	}

	void texture(u32 address, std::vector<u32> &&data)
	{
		std::vector<u32> &known = m_textures[address];
		if (known == data)
			return;
		start(TEXTURE, u32(data.size()));
		put(address);
		m_words.insert(m_words.end(), data.begin(), data.end());
		known = std::move(data);
	}

	void block(u32 number, const u32 *data, u32 count)
	{
		start(BLOCK, number);
		put(count);
		m_words.insert(m_words.end(), data, data + count);
	}

	void image(u32 number, const u8 *data, u32 length)
	{
		start(BLOCK, number);
		put(length / 4);
		const size_t at = m_words.size();
		m_words.resize(at + length / 4);
		for (u32 i = 0; i < length / 4; i++)
			m_words[at + i] = get_u32le(&data[i * 4]);
	}

	// returns the file's name, empty if it couldn't be written
	std::string write(running_machine &machine, u32 device_id, u32 vram_size, bool whole)
	{
		emu_file file(machine.options().snapshot_directory(), OPEN_FLAG_WRITE | OPEN_FLAG_CREATE | OPEN_FLAG_CREATE_PATHS);
		if (machine.video().open_next(file, "r128cap"))
			return std::string();
		u32 header[8] = { MAGIC, VERSION, device_id, vram_size, whole ? 1U : 0U, m_draws, 0, 0 };
		for (u32 &word : header)
			word = little_endianize_int32(word);
		for (u32 &word : m_words)
			word = little_endianize_int32(word);
		const size_t bytes = m_words.size() * 4;
		if ((file.write(header, sizeof(header)) != sizeof(header)) || (file.write(m_words.data(), bytes) != bytes))
			return std::string();
		return std::string(file.fullpath());
	}

private:
	static constexpr u32 MAGIC = 0x38323152;            // "R128"
	static constexpr u32 VERSION = 2;
	static constexpr size_t LIMIT = size_t(128) << 20;  // words

	void start(u32 kind, u32 value)
	{
		m_mark = m_words.size();
		put((kind << 28) | (value & 0x0fff'ffff));
	}
	void put(u32 word) { m_words.push_back(word); }

	std::vector<u32> m_words;
	std::unordered_map<u32, std::vector<u32>> m_textures;   // the ones in system memory, as last recorded
	size_t m_mark = 0;                                      // where the last record starts
	u32 m_draws = 0;
	bool m_shown = false;                                   // it started right after a picture was shown
};

} // namespace rage128

#endif // MAME_VIDEO_RAGE128_CAPTURE_H
