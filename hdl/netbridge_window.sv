// SPDX-License-Identifier: GPL-2.0-or-later
// MiSTer NetBridge: a CPU's byte window onto the shared area.
//
// For guests whose driver runs the protocol itself, typically socket mode
// (docs/SOCKETS.md) on an 8-bit machine: the CPU sets a pointer into the
// 16 KB at BASE and reads or writes bytes there through a data port that
// steps the pointer, like a video chip's VRAM port. The module only moves
// bytes; everything else (signature, commands, rings) is the driver's. It adds
// one thing a CPU cannot keep up reliably: the heartbeat byte at +0x1F, written
// about every 2^BEAT_BITS cycles while `beat` is high.
//
// Registers (a[2:0]):
//   0  ADDR_L   pointer bits 7:0
//   1  ADDR_H   pointer bits 13:8
//   2  DATA     the byte at the pointer; reading or writing steps the pointer
//   3  ID       reads 0x4E ('N')
//   4  VERSION  reads 1
//
// Bus: `cs` selects the registers for the current bus cycle and `rd` says it
// is a read; both may change in any cycle. `commit` is high in the cycle the
// CPU completes the access (cs and the CPU's own ready), which is when the
// side effects happen. `ready` drops while the access cannot complete: a DATA
// read whose word is not here yet, or any access while the write queue is
// full. `dout` is valid in the cycle `ready` is high. `ready` depends only on
// cs, rd, a and registers, never on `commit`.
//
// Reads are served from one cached 64-bit word, fetched on a miss. Setting
// the pointer empties the cache, so a driver polling a value the helper
// changes sets the pointer before each look; reading on from there is fast.
// Writes are queued and update the cached word as they go; a fetch waits for
// the queue to drain, so a read always sees the guest's own earlier writes.
module netbridge_window #(
    parameter [28:0] BASE      = 29'h7FE0000,  // DDR word address of the area (ARM 0x3FF00000)
    parameter        BEAT_BITS = 17
) (
    input  logic        clk,
    input  logic        reset,
    input  logic        beat,          // keep the heartbeat going

    input  logic        cs,
    input  logic        rd,
    input  logic  [2:0] a,
    input  logic  [7:0] din,
    input  logic        commit,
    output logic  [7:0] dout,
    output logic        ready,

    output logic [28:0] ddr_addr,
    output logic        ddr_rd,
    output logic        ddr_we,
    output logic [63:0] ddr_din,
    output logic  [7:0] ddr_be,
    input  logic        ddr_busy,
    input  logic [63:0] ddr_dout,
    input  logic        ddr_dout_ready
);

localparam QBITS = 3;                         // 8 queued writes

logic [13:0] ptr;
logic [63:0] cword;                           // cached word
logic [10:0] ctag;                            // its word address in the area
logic        cvalid;

// write queue
logic [21:0] q [0:(1<<QBITS)-1];              // {offset[13:0], data}
logic [QBITS:0] qw, qr;
wire  [QBITS:0] qn    = qw - qr;
wire            qfull = qn[QBITS];
wire            qempty = qn == '0;
wire     [21:0] qtop  = q[qr[QBITS-1:0]];

logic [BEAT_BITS-1:0] bcnt;
logic  [7:0] hb;
logic        beat_due;

wire is_data = a == 3'd2;
wire hit     = cvalid && ctag == ptr[13:3];
wire miss_rd = cs && rd && is_data && !hit;

assign ready = !(cs && qfull && !rd) && !miss_rd;

always_comb begin
    case (a)
        3'd0:    dout = ptr[7:0];
        3'd1:    dout = {2'b00, ptr[13:8]};
        3'd2:    dout = cword[{ptr[2:0], 3'b000} +: 8];
        3'd3:    dout = 8'h4E;
        3'd4:    dout = 8'h01;
        default: dout = 8'h00;
    endcase
end

localparam [1:0] S_IDLE = 2'd0, S_WR = 2'd1, S_RD = 2'd2;
logic [1:0] st;

always_ff @(posedge clk) begin
    if (reset) begin
        ptr <= '0; cvalid <= 1'b0; ctag <= '0; cword <= '0;
        qw <= '0; qr <= '0;
        st <= S_IDLE; ddr_rd <= 1'b0; ddr_we <= 1'b0; ddr_addr <= BASE; ddr_din <= '0; ddr_be <= '0;
        bcnt <= '0; hb <= 8'd0; beat_due <= 1'b0;
    end
    else begin
        // ---- CPU side
        if (cs && commit) begin
            if (rd) begin
                if (is_data) ptr <= ptr + 14'd1;
            end
            else case (a)
                3'd0: begin ptr[7:0]  <= din;      cvalid <= 1'b0; end
                3'd1: begin ptr[13:8] <= din[5:0]; cvalid <= 1'b0; end
                3'd2: begin
                    q[qw[QBITS-1:0]] <= {ptr, din};
                    qw <= qw + 1'd1;
                    if (hit) cword[{ptr[2:0], 3'b000} +: 8] <= din;
                    ptr <= ptr + 14'd1;
                end
                default: ;
            endcase
        end

        // ---- heartbeat
        bcnt <= bcnt + 1'd1;
        if (beat && &bcnt) beat_due <= 1'b1;

        // ---- DDR side
        if (ddr_rd && !ddr_busy) ddr_rd <= 1'b0;
        if (ddr_we && !ddr_busy) ddr_we <= 1'b0;
        case (st)
            S_IDLE:
                if (!qempty) begin
                    ddr_addr <= BASE + {18'd0, qtop[21:11]};
                    ddr_be   <= 8'd1 << qtop[10:8];
                    ddr_din  <= {8{qtop[7:0]}};
                    ddr_we   <= 1'b1;
                    qr <= qr + 1'd1;
                    st <= S_WR;
                end
                else if (miss_rd) begin
                    ddr_addr <= BASE + {18'd0, ptr[13:3]};
                    ddr_rd   <= 1'b1;
                    ctag     <= ptr[13:3];
                    cvalid   <= 1'b0;
                    st <= S_RD;
                end
                else if (beat_due) begin
                    ddr_addr <= BASE + 29'd3;          // +0x18..+0x1F
                    ddr_be   <= 8'h80;                 // +0x1F
                    ddr_din  <= {hb + 8'd1, 56'd0};
                    hb       <= hb + 8'd1;
                    ddr_we   <= 1'b1;
                    beat_due <= 1'b0;
                    st <= S_WR;
                end
            S_WR:
                if (!ddr_we || !ddr_busy) st <= S_IDLE;
            S_RD:
                if (!ddr_rd && ddr_dout_ready) begin
                    cword  <= ddr_dout;
                    cvalid <= 1'b1;
                    st <= S_IDLE;
                end
            default: st <= S_IDLE;
        endcase
    end
end

endmodule
