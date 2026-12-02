// SPDX-License-Identifier: GPL-3.0-or-later
//
// The graphics processor's front end: the command processor (CP, 0xCC000000)
// that reads the GX FIFO, and the pixel engine (PE, 0xCC001000) registers
// with the draw-done ("finish") and token interrupts that games wait on.
//
// FIFO data is decoded as soon as the CPU writes it (the FIFO is normally
// linked to the CPU's write-gather pipe). Register loads and draws go to the
// rendering front end (gx/frontend.h), which builds frames for the renderer.
// Based on Dolphin's CommandProcessor.cpp and PixelEngine.cpp (Copyright
// Dolphin Emulator Project, GPL-2.0-or-later).
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include "gx/decoder.h"
#include "gx/frontend.h"
#include "hw/hardware.h"

namespace gx {

class Gpu : public Sink {
 public:
  explicit Gpu(hw::Hardware& hw);
  ~Gpu() override;

  // Register blocks to map at 0x0000 (CP) and 0x1000 (PE).
  std::unique_ptr<hw::Device> make_cp_device();
  std::unique_ptr<hw::Device> make_pe_device();

  // Called after each 32-byte burst of the write-gather pipe lands in RAM.
  void on_gather_burst();

  u64 frames() const { return copies_.load(std::memory_order_relaxed); }  // EFB copies
  u64 draws() const { return draws_.load(std::memory_order_relaxed); }

  // CPU access to the EFB (0xC8000000-0xC8FFFFFF). Called without the
  // hardware's lock; with the GX thread, after it has drawn what came before.
  u32 efb_read(u32 address);
  void efb_write(u32 address, u32 value);

  // Where rendered frames go (nullptr: register state only, nothing drawn).
  void set_output(FrameOutput* output);

  // Decodes and draws the FIFO's commands on a thread of their own (as
  // Dolphin's "dual core"), so the game's next commands overlap the drawing of
  // the last ones. Set once, before the machine runs.
  void set_threaded(bool threaded);
  bool threaded() const { return threaded_; }
  Frontend& frontend() { return frontend_; }

  // Sink
  void bp_write(u8 reg, u32 value) override;
  void xf_write(u16 address, std::span<const u8> words) override { frontend_.xf_write(address, words); }
  void indexed_load(u8 opcode, u32 value) override { frontend_.indexed_load(opcode, value, decoder_.cp_regs()); }
  void draw(u8 primitive, u8 vat, u16 count, std::span<const u8> vertices) override;

 private:
  friend class CpDevice;
  friend class PeDevice;

  // CP
  u16 cp_reg_read(u32 offset);
  void cp_reg_write(u32 offset, u16 value);
  void run();  // consumes the FIFO from the read pointer
  void update_cp_interrupt();
  u32 distance() const;

  // PE
  u16 pe_reg_read(u32 offset);
  void pe_reg_write(u32 offset, u16 value);
  void update_pe_interrupts();
  void signal(bool finish, bool token_interrupt, u16 token);

  // The GX thread
  void worker_main();
  void drain();               // waits until the GX thread has drawn all it was given
  void consume(std::vector<u8>& bytes);  // decodes what it can, keeps the rest in pending_

  static std::span<const u8> read_display_list(void* context, u32 address, u32 size);
  static const u8* read_memory(void* context, u32 address, u32 size);

  hw::Hardware& hw_;
  Frontend frontend_;
  Decoder decoder_;
  bool running_ = false;       // guards against re-entry while decoding
  std::vector<u8> pending_;    // FIFO bytes not yet forming a complete command

  // CP registers
  u16 cp_ctrl_ = 0x0010;  // linked, reads disabled
  u16 perf_select_ = 0, unk_0a_ = 0;
  u32 base_ = 0, end_ = 0, hi_watermark_ = 0x03FFFFE0, lo_watermark_ = 0;
  u32 rw_distance_ = 0, wptr_ = 0, rptr_ = 0, breakpoint_ = 0;
  bool cp_interrupt_ = false;

  // PE registers
  std::array<u16, 0x30 / 2> pe_regs_{};
  u16 pe_ctrl_ = 0;  // token/finish interrupt enables
  u16 token_ = 0;
  bool token_signaled_ = false, finish_signaled_ = false;

  std::atomic<u64> copies_{0}, draws_{0};

  // The GX thread: the game appends FIFO bytes to queue_ (under the hardware's
  // lock, never waiting there); the thread takes them all at once.
  bool threaded_ = false;
  std::thread worker_;
  std::mutex queue_mutex_;
  std::condition_variable work_cv_;  // bytes queued, or stop
  std::condition_variable idle_cv_;  // room in the queue, or all drawn
  std::vector<u8> queue_;
  bool busy_ = false, stop_ = false;
  std::mutex frontend_mutex_;  // the frontend: the GX thread's batches, the EFB's accesses
};

}  // namespace gx
