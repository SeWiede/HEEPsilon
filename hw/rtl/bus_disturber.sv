// Copyright 2026 HEEPsilon contributors
// Solderpad Hardware License, Version 2.1, see LICENSE.md for details.
// SPDX-License-Identifier: Apache-2.0 WITH SHL-2.1
//
// bus_disturber: a configurable source of bus contention for experiments.
// Independent of the CGRA. Transparent after reset: all delays 0, master off.
//
// Two halves, usable separately or together:
//
// 1. Slow slave (register-bus peripheral). Four address windows; an access to
//    window k completes only after DELAY[k] cycles. The peripheral sits behind
//    X-HEEP's internal bus (external peripheral port), so while an access is
//    pending the shared bus path is held, like a slow memory on the main bus.
//    Each window holds one scratch word (reads return it, writes set it).
//
// 2. Traffic master (OBI). Issues one access at a time to TG_ADDR (+ offset
//    stepping through TG_SPAN bytes), read or write, during the first
//    TG_ACTIVE cycles of every TG_PERIOD-cycle period. Counts granted
//    requests, cycles waiting for grant and cycles waiting for the response,
//    so the contention it actually met can be measured, not just its offered
//    load. The master can also target the slow windows of this unit.
//
// Register map (offsets within the 4 KB block):
//   0x000 CTRL        [0] TG_EN  [1] TG_WRITE  [2] CLEAR (counters, self-clears)
//   0x004 TG_ADDR     target base address (word aligned)
//   0x008 TG_SPAN     bytes stepped through from TG_ADDR (0 or 4: fixed address)
//   0x00C TG_PERIOD   period in cycles (0: no period, always active)
//   0x010 TG_ACTIVE   active cycles at the start of each period
//   0x014 TG_WDATA    data written in write mode
//   0x020 TG_REQS     ro: granted requests
//   0x024 TG_WAIT_GNT ro: cycles with a request waiting for grant
//   0x028 TG_WAIT_RSP ro: cycles waiting for the response after grant
//   0x040+4k DELAY[k] response delay of slow window k, cycles (k = 0..3)
//   0x060+4k ACCESSES[k] ro: completed accesses to slow window k
//   0x800+0x100*k     slow window k (any word inside it)

module bus_disturber
  import obi_pkg::*;
  import reg_pkg::*;
#(
    parameter int unsigned NumWindows = 4
) (
    input logic clk_i,
    input logic rst_ni,

    // Register bus slave: configuration + slow windows
    input  reg_req_t reg_req_i,
    output reg_rsp_t reg_rsp_o,

    // OBI master: traffic generator
    output obi_req_t  master_req_o,
    input  obi_resp_t master_resp_i
);

  localparam logic [11:0] CTRL_OFF = 12'h000;
  localparam logic [11:0] TG_ADDR_OFF = 12'h004;
  localparam logic [11:0] TG_SPAN_OFF = 12'h008;
  localparam logic [11:0] TG_PERIOD_OFF = 12'h00C;
  localparam logic [11:0] TG_ACTIVE_OFF = 12'h010;
  localparam logic [11:0] TG_WDATA_OFF = 12'h014;
  localparam logic [11:0] TG_REQS_OFF = 12'h020;
  localparam logic [11:0] TG_WAIT_GNT_OFF = 12'h024;
  localparam logic [11:0] TG_WAIT_RSP_OFF = 12'h028;
  localparam logic [11:0] DELAY_OFF = 12'h040;
  localparam logic [11:0] ACCESSES_OFF = 12'h060;

  // ---------------------------------------------------------------------------
  // Configuration registers
  // ---------------------------------------------------------------------------
  logic        tg_en_q, tg_write_q;
  logic [31:0] tg_addr_q, tg_span_q, tg_period_q, tg_active_q, tg_wdata_q;
  logic [31:0] tg_reqs_q, tg_wait_gnt_q, tg_wait_rsp_q;
  logic [31:0] delay_q[NumWindows];
  logic [31:0] accesses_q[NumWindows];
  logic [31:0] scratch_q[NumWindows];
  logic        clear;

  // ---------------------------------------------------------------------------
  // Register bus access decode
  // ---------------------------------------------------------------------------
  logic [11:0] off;
  logic in_window;
  logic [$clog2(NumWindows)-1:0] win;
  logic [31:0] cnt_q;  // cycles the current window access has waited
  logic ready;
  logic handshake;

  assign off = reg_req_i.addr[11:0];
  assign in_window = off[11];
  assign win = off[8+:$clog2(NumWindows)];

  // Configuration registers answer immediately; a window access answers once
  // it has waited DELAY[win] cycles.
  assign ready = !in_window || (cnt_q >= delay_q[win]);
  assign handshake = reg_req_i.valid && ready;

  always_ff @(posedge clk_i or negedge rst_ni) begin
    if (!rst_ni) begin
      cnt_q <= '0;
    end else if (reg_req_i.valid && in_window && !ready) begin
      cnt_q <= cnt_q + 1;
    end else begin
      cnt_q <= '0;
    end
  end

  always_comb begin
    reg_rsp_o.ready = ready;
    reg_rsp_o.error = 1'b0;
    reg_rsp_o.rdata = '0;
    if (in_window) begin
      reg_rsp_o.rdata = scratch_q[win];
    end else begin
      unique case (off)
        CTRL_OFF:        reg_rsp_o.rdata = {30'b0, tg_write_q, tg_en_q};
        TG_ADDR_OFF:     reg_rsp_o.rdata = tg_addr_q;
        TG_SPAN_OFF:     reg_rsp_o.rdata = tg_span_q;
        TG_PERIOD_OFF:   reg_rsp_o.rdata = tg_period_q;
        TG_ACTIVE_OFF:   reg_rsp_o.rdata = tg_active_q;
        TG_WDATA_OFF:    reg_rsp_o.rdata = tg_wdata_q;
        TG_REQS_OFF:     reg_rsp_o.rdata = tg_reqs_q;
        TG_WAIT_GNT_OFF: reg_rsp_o.rdata = tg_wait_gnt_q;
        TG_WAIT_RSP_OFF: reg_rsp_o.rdata = tg_wait_rsp_q;
        default: begin
          for (int k = 0; k < NumWindows; k++) begin
            if (off == DELAY_OFF + 12'(4 * k)) reg_rsp_o.rdata = delay_q[k];
            if (off == ACCESSES_OFF + 12'(4 * k)) reg_rsp_o.rdata = accesses_q[k];
          end
        end
      endcase
    end
  end

  assign clear = handshake && reg_req_i.write && !in_window && off == CTRL_OFF
                 && reg_req_i.wdata[2];

  always_ff @(posedge clk_i or negedge rst_ni) begin
    if (!rst_ni) begin
      tg_en_q     <= 1'b0;
      tg_write_q  <= 1'b0;
      tg_addr_q   <= '0;
      tg_span_q   <= '0;
      tg_period_q <= '0;
      tg_active_q <= '0;
      tg_wdata_q  <= '0;
      for (int k = 0; k < NumWindows; k++) begin
        delay_q[k]    <= '0;
        accesses_q[k] <= '0;
        scratch_q[k]  <= '0;
      end
    end else if (handshake) begin
      if (in_window) begin
        accesses_q[win] <= accesses_q[win] + 1;
        if (reg_req_i.write) scratch_q[win] <= reg_req_i.wdata;
      end else if (reg_req_i.write) begin
        unique case (off)
          CTRL_OFF: begin
            tg_en_q    <= reg_req_i.wdata[0];
            tg_write_q <= reg_req_i.wdata[1];
          end
          TG_ADDR_OFF:   tg_addr_q <= {reg_req_i.wdata[31:2], 2'b00};
          TG_SPAN_OFF:   tg_span_q <= reg_req_i.wdata;
          TG_PERIOD_OFF: tg_period_q <= reg_req_i.wdata;
          TG_ACTIVE_OFF: tg_active_q <= reg_req_i.wdata;
          TG_WDATA_OFF:  tg_wdata_q <= reg_req_i.wdata;
          default: begin
            for (int k = 0; k < NumWindows; k++)
              if (off == DELAY_OFF + 12'(4 * k)) delay_q[k] <= reg_req_i.wdata;
          end
        endcase
        if (clear)
          for (int k = 0; k < NumWindows; k++) accesses_q[k] <= '0;
      end
    end
  end

  // ---------------------------------------------------------------------------
  // Traffic master: one access at a time
  // ---------------------------------------------------------------------------
  typedef enum logic [1:0] {
    TG_IDLE,
    TG_REQ,
    TG_RSP
  } tg_state_e;

  tg_state_e tg_state_q, tg_state_d;
  logic [31:0] period_cnt_q;
  logic [31:0] tg_off_q;
  logic active_slot;

  // Inside the active part of the period? TG_PERIOD = 0 means always active.
  assign active_slot = (tg_period_q == 0) || (period_cnt_q < tg_active_q);

  always_comb begin
    tg_state_d = tg_state_q;
    unique case (tg_state_q)
      TG_IDLE: if (tg_en_q && active_slot) tg_state_d = TG_REQ;
      TG_REQ:  if (master_resp_i.gnt) tg_state_d = TG_RSP;
      TG_RSP:  if (master_resp_i.rvalid) tg_state_d = TG_IDLE;
      default: tg_state_d = TG_IDLE;
    endcase
  end

  assign master_req_o.req   = (tg_state_q == TG_REQ);
  assign master_req_o.we    = tg_write_q;
  assign master_req_o.be    = 4'hF;
  assign master_req_o.addr  = tg_addr_q + tg_off_q;
  assign master_req_o.wdata = tg_wdata_q;

  always_ff @(posedge clk_i or negedge rst_ni) begin
    if (!rst_ni) begin
      tg_state_q    <= TG_IDLE;
      period_cnt_q  <= '0;
      tg_off_q      <= '0;
      tg_reqs_q     <= '0;
      tg_wait_gnt_q <= '0;
      tg_wait_rsp_q <= '0;
    end else begin
      tg_state_q <= tg_state_d;

      if (tg_period_q == 0 || period_cnt_q >= tg_period_q - 1) period_cnt_q <= '0;
      else period_cnt_q <= period_cnt_q + 1;

      if (tg_state_q == TG_REQ && master_resp_i.gnt) begin
        tg_reqs_q <= tg_reqs_q + 1;
        if (tg_span_q <= 4 || tg_off_q + 4 >= tg_span_q) tg_off_q <= '0;
        else tg_off_q <= tg_off_q + 4;
      end
      if (tg_state_q == TG_REQ && !master_resp_i.gnt) tg_wait_gnt_q <= tg_wait_gnt_q + 1;
      if (tg_state_q == TG_RSP && !master_resp_i.rvalid) tg_wait_rsp_q <= tg_wait_rsp_q + 1;

      if (clear) begin
        tg_reqs_q     <= '0;
        tg_wait_gnt_q <= '0;
        tg_wait_rsp_q <= '0;
      end
    end
  end

  // Unused response data
  logic [31:0] unused_rdata;
  assign unused_rdata = master_resp_i.rdata;

endmodule
