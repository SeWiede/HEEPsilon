// Copyright 2022 EPFL
// Solderpad Hardware License, Version 2.1, see LICENSE.md for details.
// SPDX-License-Identifier: Apache-2.0 WITH SHL-2.1

module peripheral_regs
  import cgra_pkg::*;
  import reg_pkg::*;
(
  input  logic                               clk_i,
  input  logic                               rst_ni,
  input  logic                               acc_ack_i,
  input  logic     [              N_COL-1:0] col_stall_i,
  input  reg_req_t                           reg_req_i,
  output reg_rsp_t                           reg_rsp_o,
  input  logic     [              N_COL-1:0] acc_req_i,
  input  logic     [              N_COL-1:0] acc_end_i,
  input  logic     [              N_COL-1:0] killed_i,
  output logic     [              N_COL-1:0] col_status_o,
  output logic     [KER_CONF_N_REG_LOG2-1:0] ker_id_o,
  output logic     [           DP_WIDTH-1:0] rd_ptr_o [0:MAX_COL_REQ-1],
  output logic     [           DP_WIDTH-1:0] wr_ptr_o [0:MAX_COL_REQ-1],
  output logic     [              N_COL-1:0] kill_req_o
);

  import cgra_reg_pkg::*;

  cgra_reg2hw_t reg2hw;
  cgra_hw2reg_t hw2reg;

  logic [N_COL-1:0] col_status;
  logic perf_cnt_en;
  logic perf_cnt_reset;

  assign col_status_o = col_status;

  assign perf_cnt_en    = reg2hw.perf_cnt_enable.q;
  assign perf_cnt_reset = reg2hw.perf_cnt_reset.q;


  // Columns' read and write pointers
  always_comb
  begin
    ker_id_o = reg2hw.kernel_id.q[KER_CONF_N_REG_LOG2-1:0];

% for col in range(cgra_max_columns):
    rd_ptr_o[${col}] = reg2hw.ptr_in_col_${col}.q;
    wr_ptr_o[${col}] = reg2hw.ptr_out_col_${col}.q;
% endfor
  end

  // Reset/update performance counters
  assign hw2reg.perf_cnt_total_kernels.de = perf_cnt_reset | (perf_cnt_en & acc_ack_i);
  assign hw2reg.perf_cnt_total_kernels.d  = perf_cnt_reset == 1'b1 ? '0 : reg2hw.perf_cnt_total_kernels.q + 1;

% for col in range(cgra_num_columns):
  assign hw2reg.perf_cnt_col_${col}_active_cycles.de = perf_cnt_reset | (perf_cnt_en & (col_status[${col}] | acc_req_i[${col}]));
  assign hw2reg.perf_cnt_col_${col}_active_cycles.d  = perf_cnt_reset == 1'b1 ? '0 : reg2hw.perf_cnt_col_${col}_active_cycles.q + 1;
  assign hw2reg.perf_cnt_col_${col}_stall_cycles.de  = perf_cnt_reset | (perf_cnt_en & col_stall_i[${col}]);
  assign hw2reg.perf_cnt_col_${col}_stall_cycles.d   = perf_cnt_reset == 1'b1 ? '0 : reg2hw.perf_cnt_col_${col}_stall_cycles.q + 1;
% endfor

  // Disable reset
  assign hw2reg.perf_cnt_reset.de = perf_cnt_reset;
  assign hw2reg.perf_cnt_reset.d  = '0;

  // Preemption.
  //
  // KILL_REQ is write-1-to-set, so software sets merge with the hardware clear
  // below instead of overwriting it. A bit survives only while its column is
  // busy, has not just ended, and is not being cancelled through KILL_CLR. A
  // kill sent to an idle column is therefore dropped instead of aborting the
  // next kernel launched there.
  //
  // Not covered: a kill written between the KERNEL_ID write and the launch ack
  // hits a column that is not busy yet and is dropped as well.
  logic [N_COL-1:0] kill_q;
  logic [N_COL-1:0] kill_keep;
  logic [N_COL-1:0] launch;
  logic             kill_pending;
  logic             kill_pending_q;

  assign kill_q    = reg2hw.kill_req.q[N_COL-1:0];
  assign kill_keep = col_status & ~acc_end_i & ~reg2hw.kill_clr.q[N_COL-1:0];
  assign launch    = acc_ack_i ? acc_req_i : '0;

  assign kill_req_o = kill_q;

  assign hw2reg.kill_req.de = |(kill_q & ~kill_keep);
  assign hw2reg.kill_req.d  = kill_q & kill_keep;

  // KILL_CLR self-clears after one cycle
  assign hw2reg.kill_clr.de = |reg2hw.kill_clr.q;
  assign hw2reg.kill_clr.d  = '0;

  // KILLED: set when a column ends because of a kill, cleared on next launch
  assign hw2reg.killed.de = (|killed_i) | (|launch);
  assign hw2reg.killed.d  = (reg2hw.killed.q & ~launch) | killed_i;

  // KILL_LAT_CYCLES: counts cycles with a pending kill on a busy column,
  // restarting at 1 at the first cycle of each new kill episode
  assign kill_pending = |(kill_q & col_status);

  always_ff @(posedge clk_i or negedge rst_ni) begin
    if (!rst_ni) kill_pending_q <= 1'b0;
    else         kill_pending_q <= kill_pending;
  end

  assign hw2reg.kill_lat_cycles.de = kill_pending;
  assign hw2reg.kill_lat_cycles.d  = kill_pending_q ? reg2hw.kill_lat_cycles.q + 1 : 32'd1;

  // Clear kernel ID request
  assign hw2reg.kernel_id.de = acc_ack_i;
  assign hw2reg.kernel_id.d  = '0;

  // Update CGRA column status:
  // 0 - Column is free
  // 1 - Column is used
  assign col_status = reg2hw.col_status.q;
  assign hw2reg.col_status.de = ((|acc_req_i) & acc_ack_i) | (|acc_end_i);
  assign hw2reg.col_status.d  = ((|acc_req_i) & acc_ack_i) == 1'b1 ? (col_status | acc_req_i) : (col_status & ~acc_end_i);

  cgra_reg_top #(
      .reg_req_t(reg_req_t),
      .reg_rsp_t(reg_rsp_t)
  ) cgra_reg_top_i (
      .clk_i,
      .rst_ni,
      .reg_req_i,
      .reg_rsp_o,
      .reg2hw,
      .hw2reg,
      .devmode_i(1'b1)
  );

endmodule
