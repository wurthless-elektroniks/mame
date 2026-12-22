// license:BSD-3-Clause
// copyright-holders:<author>
/*
    ATI Rage: capture of everything that draws (local debugging aid, not for upstream)

    Compiled in only with ATIRAGE_CAPTURE defined in atirage.h, which adds a switch to the machine
    configuration menu.  With "3D capture" switched on there, the device writes a file into the
    snapshot folder: the registers, palette and VRAM as they are, then every register write and every CPU
    write to VRAM in the order they arrive, and when it's switched off again the registers, palette and
    VRAM once more.  Playing the writes back from the first state has to give the last one, so a capture
    can be checked before it's used.  pcipoke's tools/atirage_capture.py reads it.

    The file is little-endian 32-bit words.  A header of four words (MAGIC, VERSION, CONFIG_CHIP_ID, VRAM
    size) and then records of three: kind (31:28) and offset (27:0), mask, data.

      REG0, REG1  a write to register block 0 or 1: byte offset, mem_mask, data
      VRAM        a CPU write to VRAM: byte offset, mem_mask, data; the low byte at the lowest address
      FRAME       the start of a vertical blank: number since the start, 0, emulated time in us since the start
      BLOCK       the offset is a block number, the mask the length in bytes (a multiple of 4), and that
                  many bytes follow
*/

#ifndef MAME_VIDEO_ATIRAGE_CAPTURE_H
#define MAME_VIDEO_ATIRAGE_CAPTURE_H

#pragma once

#include "emuopts.h"
#include "fileio.h"
#include "video.h"

#include "endianness.h"

#include <memory>
#include <string>
#include <vector>


class atirage_capture
{
public:
	enum : u32 { REG0 = 0, REG1 = 1, VRAM = 2, FRAME = 3, BLOCK = 4 };

	// blocks: the state at the start, and 16 higher the state at the end
	enum : u32 { REGS0 = 0, REGS1 = 1, PALETTE = 2, MISC = 3, IMAGE = 4, AT_END = 16 };

	bool active() const { return m_file != nullptr; }
	bool full() const { return m_bytes >= LIMIT; }
	u64 bytes() const { return m_bytes; }
	std::string const &path() const { return m_path; }

	bool open(running_machine &machine, u32 chip_id, u32 vram_size)
	{
		auto file = std::make_unique<emu_file>(machine.options().snapshot_directory(), OPEN_FLAG_WRITE | OPEN_FLAG_CREATE | OPEN_FLAG_CREATE_PATHS);
		if (machine.video().open_next(*file, "r2cap"))
			return false;

		m_file = std::move(file);
		m_path = m_file->fullpath();
		m_bytes = 0;
		m_words.reserve(BUFFER);
		for (u32 const word : { MAGIC, VERSION, chip_id, vram_size })
			put(word);
		return true;
	}

	void close()
	{
		flush();
		m_file.reset();
	}

	void record(u32 kind, u32 offset, u32 mask, u32 data)
	{
		if (!m_file)
			return;
		put((kind << 28) | offset);
		put(mask);
		put(data);
	}

	void block(u32 number, u32 const *words, u32 count)
	{
		record(BLOCK, number, count * 4, 0);
		for (u32 i = 0; i < count; i++)
			put(words[i]);
	}

	void raw_block(u32 number, u8 const *data, u32 length)
	{
		record(BLOCK, number, length, 0);
		flush();
		m_file->write(data, length);
		m_bytes += length;
	}

private:
	static constexpr u32 MAGIC = 0x50434152;    // "RACP"
	static constexpr u32 VERSION = 1;
	static constexpr size_t BUFFER = 1 << 18;   // words
	static constexpr u64 LIMIT = u64(512) << 20;

	void put(u32 word)
	{
		m_words.push_back(little_endianize_int32(word));
		if (m_words.size() == BUFFER)
			flush();
	}

	void flush()
	{
		if (!m_words.empty())
			m_file->write(&m_words[0], m_words.size() * 4);
		m_bytes += m_words.size() * 4;
		m_words.clear();
	}

	std::unique_ptr<emu_file> m_file;
	std::string m_path;
	std::vector<u32> m_words;
	u64 m_bytes = 0;
};

#endif // MAME_VIDEO_ATIRAGE_CAPTURE_H
