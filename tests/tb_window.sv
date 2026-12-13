// SPDX-License-Identifier: GPL-2.0-or-later
// netbridge_window: a CPU-style bus master against a DDR model with random
// wait states and read latency, plus a "helper" that changes memory behind
// the window's back.
`timescale 1ns/1ps
module tb_window;

logic clk = 0, reset = 1;
always #5 clk = ~clk;

logic        cs = 0, rd = 0;
logic  [2:0] a = 0;
logic  [7:0] din = 0;
wire   [7:0] dout;
wire         ready;
wire         commit = cs && ready;

wire  [28:0] ddr_addr;
wire         ddr_rd, ddr_we;
wire  [63:0] ddr_din;
wire   [7:0] ddr_be;
logic        ddr_busy = 0;
logic [63:0] ddr_dout = 0;
logic        ddr_dout_ready = 0;

netbridge_window #(.BEAT_BITS(8)) dut (
    .clk, .reset, .beat(1'b1),
    .cs, .rd, .a, .din, .commit, .dout, .ready,
    .ddr_addr, .ddr_rd, .ddr_we, .ddr_din, .ddr_be, .ddr_busy, .ddr_dout, .ddr_dout_ready
);

// ---- DDR model: 2048 words from 0x7FE0000, random busy and latency
logic [63:0] mem [0:2047];
int          lat;
logic [63:0] pend;
logic        pending = 0;
int          errors = 0;

always @(posedge clk) begin
    ddr_dout_ready <= 1'b0;
    ddr_busy <= ($urandom % 4) == 0;
    if (!ddr_busy) begin
        if (ddr_we) begin
            if (ddr_addr < 29'h7FE0000 || ddr_addr >= 29'h7FE0800) begin
                $display("FAIL write outside the area: %h", ddr_addr); errors++;
            end
            else for (int i = 0; i < 8; i++)
                if (ddr_be[i]) mem[ddr_addr - 29'h7FE0000][8*i +: 8] <= ddr_din[8*i +: 8];
        end
        if (ddr_rd) begin
            if (pending) begin $display("FAIL second read while one is pending"); errors++; end
            pend <= mem[ddr_addr - 29'h7FE0000];
            pending <= 1'b1;
            lat <= 2 + $urandom % 12;
        end
    end
    if (pending) begin
        if (lat == 0) begin ddr_dout <= pend; ddr_dout_ready <= 1'b1; pending <= 1'b0; end
        else lat <= lat - 1;
    end
end

function automatic logic [7:0] mbyte(int off);
    return mem[off >> 3][8*(off & 7) +: 8];
endfunction

// ---- one CPU bus cycle, held until the window is ready
int stall_cycles = 0;
task automatic bus(input logic r, input logic [2:0] ad, input logic [7:0] d, output logic [7:0] q);
    logic done;
    @(negedge clk);
    cs = 1; rd = r; a = ad; din = d;
    // the CPU samples ready and the data at the end of the cycle: just
    // before the edge that commits the access
    done = 0;
    while (!done) begin
        #4;
        if (ready) begin q = dout; done = 1; end
        else stall_cycles++;
        @(negedge clk);
    end
    cs = 0;
    // a few idle cycles, as between 6502 accesses
    repeat ($urandom % 4) @(posedge clk);
endtask

task automatic wr(input logic [2:0] ad, input logic [7:0] d);
    logic [7:0] q; bus(0, ad, d, q);
endtask
task automatic rdb(input logic [2:0] ad, output logic [7:0] q);
    bus(1, ad, 8'h00, q);
endtask
task automatic setp(input int p);
    wr(3'd0, p[7:0]); wr(3'd1, p[15:8]);
endtask

logic [7:0] q;
int i, base;
logic [7:0] beat0;

initial begin
    for (i = 0; i < 2048; i++) mem[i] = {$urandom, $urandom};
    repeat (4) @(posedge clk);
    reset = 0;

    rdb(3'd3, q); if (q !== 8'h4E) begin $display("FAIL ID %h", q); errors++; end
    rdb(3'd4, q); if (q !== 8'h01) begin $display("FAIL VERSION %h", q); errors++; end

    // write 300 bytes from an odd offset, so words are partly written
    base = 16'h0803;
    setp(base);
    for (i = 0; i < 300; i++) wr(3'd2, 8'(i * 7 + 3));
    rdb(3'd0, q); if (q !== 8'(base + 300)) begin $display("FAIL ptr lo after writes %h", q); errors++; end
    rdb(3'd1, q); if (q !== 8'((base + 300) >> 8)) begin $display("FAIL ptr hi after writes %h", q); errors++; end
    // read back through the window
    setp(base);
    for (i = 0; i < 300; i++) begin
        rdb(3'd2, q);
        if (q !== 8'(i * 7 + 3)) begin $display("FAIL readback %0d: %h", i, q); errors++; end
    end
    // and in memory, with the neighbours untouched
    repeat (50) @(posedge clk);
    for (i = 0; i < 300; i++)
        if (mbyte(base + i) !== 8'(i * 7 + 3)) begin $display("FAIL mem %0d: %h", i, mbyte(base + i)); errors++; end

    // read right after a write to the same word: sees its own write
    setp(16'h0400);
    wr(3'd2, 8'hA1);
    setp(16'h0400);
    rdb(3'd2, q); if (q !== 8'hA1) begin $display("FAIL read-after-write %h", q); errors++; end

    // the helper changes a counter: a fresh pointer sees it
    setp(16'h0102); rdb(3'd2, q);
    mem[16'h0102 >> 3][8*2 +: 16] = 16'hBEEF;
    setp(16'h0102);
    rdb(3'd2, q); if (q !== 8'hEF) begin $display("FAIL fresh lo %h", q); errors++; end
    rdb(3'd2, q); if (q !== 8'hBE) begin $display("FAIL fresh hi %h", q); errors++; end

    // back-to-back writes with a busy DDR fill the queue: none lost
    setp(16'h1000);
    force ddr_busy = 1'b1;
    fork
        begin repeat (200) @(posedge clk); release ddr_busy; end
        for (i = 0; i < 20; i++) wr(3'd2, 8'(8'h40 + i));
    join
    repeat (100) @(posedge clk);
    for (i = 0; i < 20; i++)
        if (mbyte(16'h1000 + i) !== 8'(8'h40 + i)) begin $display("FAIL queued write %0d: %h", i, mbyte(16'h1000 + i)); errors++; end

    // heartbeat moves
    beat0 = mbyte(16'h1F);
    repeat (2000) @(posedge clk);
    if (mbyte(16'h1F) === beat0) begin $display("FAIL no heartbeat"); errors++; end

    $display("stall cycles: %0d", stall_cycles);
    if (errors == 0) $display("PASS"); else $display("FAIL: %0d errors", errors);
    $finish;
end

initial begin #20_000_000 $display("FAIL timeout"); $finish; end

endmodule
