`timescale 1ns/1ps
// Original and repaired RTL, same stimulus: the window pattern between frame
// syncs must match cycle for cycle, and the DMA-start latch must report.
`ifndef CNT_HALF
 `define CNT_HALF 2.0
`endif
module tb_pps_equiv;
    reg cnt_clk = 0, axi_clk = 0, resetn = 0, pps = 0, trig = 0;
    always #(`CNT_HALF) cnt_clk = ~cnt_clk;
    always #5 axi_clk = ~axi_clk;
    reg [6:0] awaddr = 0, araddr = 0; reg [31:0] wdata = 0;
    reg awvalid = 0, wvalid = 0, arvalid = 0;
    wire bvalid, rvalid, bv2; wire [31:0] rdata;
    wire s0, e0, x0, p0, s1, e1, x1, p1;
`define PORTS(S,E,X,P,B,R,D) \
        .cnt_clk(cnt_clk), .cnt_resetn(resetn), .pps_in(pps), .latch_trig(trig), \
        .tdd_sync(S), .tdd_enable(E), .tdd_txnrx(X), .pps_tick(P), \
        .s_axi_aclk(axi_clk), .s_axi_aresetn(resetn), \
        .s_axi_awaddr(awaddr), .s_axi_awprot(3'b0), .s_axi_awvalid(awvalid), \
        .s_axi_wdata(wdata), .s_axi_wstrb(4'hF), .s_axi_wvalid(wvalid), \
        .s_axi_bvalid(B), .s_axi_bready(1'b1), \
        .s_axi_araddr(araddr), .s_axi_arprot(3'b0), .s_axi_arvalid(arvalid), \
        .s_axi_rvalid(R), .s_axi_rdata(D), .s_axi_rready(1'b1)
    wire r2; wire [31:0] d2;
    pps_counter_orig old_dut (`PORTS(s0,e0,x0,p0,bv2,r2,d2));
    pps_counter      new_dut (`PORTS(s1,e1,x1,p1,bvalid,rvalid,rdata));

    integer failures = 0, frames = 0, cfgs = 0;
    task wr(input [6:0] a, input [31:0] d);
        begin
            @(negedge axi_clk); awaddr = a; wdata = d; awvalid = 1; wvalid = 1;
            wait (bvalid); @(negedge axi_clk); awvalid = 0; wvalid = 0; @(negedge axi_clk);
        end
    endtask
    task rd(input [6:0] a, output [31:0] d);
        begin
            @(negedge axi_clk); araddr = a; arvalid = 1;
            wait (rvalid); d = rdata; @(negedge axi_clk); arvalid = 0; @(negedge axi_clk);
        end
    endtask

    // Record {enable,txnrx} per sample from each sync pulse, then compare.
    reg [1:0] log0 [0:4095], log1 [0:4095];
    integer n0 = -1, n1 = -1, len0 = 0, len1 = 0;
    task automatic capture_one(input integer which);
        integer n;
        begin
            n = 0;
            if (which == 0) begin
                @(posedge s0);
                do begin #0.05; log0[n] = {e0,x0}; n++; @(posedge cnt_clk); #0.05; end while (s0 !== 1'b1 && n < 4096);
                len0 = n;
            end else begin
                @(posedge s1);
                do begin #0.05; log1[n] = {e1,x1}; n++; @(posedge cnt_clk); #0.05; end while (s1 !== 1'b1 && n < 4096);
                len1 = n;
            end
        end
    endtask

    task run_cfg(input [31:0] fl, ra, ro, ta, to, input [4:0] ctl);
        integer i, bad;
        begin
            wr(7'h1C, 0); repeat (20) @(posedge axi_clk); repeat (8) @(posedge cnt_clk);
            wr(7'h20, fl); wr(7'h24, ra); wr(7'h28, ro); wr(7'h2C, ta); wr(7'h30, to);
            wr(7'h1C, ctl);
            repeat (3*fl + 40) @(posedge cnt_clk);
            fork capture_one(0); capture_one(1); join
            bad = (len0 != len1 || len0 != fl);
            for (i = 0; i < len0 && i < len1; i++) if (log0[i] !== log1[i]) bad++;
            cfgs++;
            if (bad) begin failures++; $display("FAIL: window fl=%0d rx=%0d:%0d tx=%0d:%0d len %0d/%0d", fl, ra, ro, ta, to, len0, len1); end
        end
    endtask

    integer i, fl, a, b, c, d, seed = 7;
    reg [31:0] v0, v1;
    initial begin
        repeat (10) @(posedge axi_clk); resetn = 1; repeat (20) @(posedge axi_clk);
        run_cfg(100, 0, 40, 50, 90, 5'h05);
        run_cfg(100, 1, 2, 2, 100, 5'h05);
        run_cfg(3, 0, 1, 1, 2, 5'h05);
        run_cfg(64, 0, 64, 0, 0, 5'h1D);
        for (i = 0; i < 24; i++) begin
            fl = 4 + ($urandom(seed) % 90);
            a = $urandom % fl; b = $urandom % (fl+1); c = $urandom % fl; d = $urandom % (fl+1);
            run_cfg(fl, a, b, c, d, 5'h05);
        end
        $display("%s: %0d window configurations identical to original", failures ? "FAIL" : "ok", cfgs);

        // PPS re-anchor: both must emit sync and tick on the same sample edge
        run_cfg(500, 0, 200, 250, 400, 5'h07);
        b = 0;
        fork
            begin repeat (37) @(posedge cnt_clk); @(negedge cnt_clk); pps = 1; repeat (10) @(negedge cnt_clk); pps = 0; end
            repeat (80) begin @(posedge cnt_clk); #0.05; if ({s0,p0,e0,x0} !== {s1,p1,e1,x1}) b++; end
        join
        if (b) failures++;
        $display("%s: PPS re-anchor identical (%0d differing samples)", b ? "FAIL" : "ok", b);

        // DMA-start latch is reported through the bundle
        rd(7'h40, v0); @(negedge cnt_clk); trig = 1; repeat (4) @(negedge cnt_clk); trig = 0;
        repeat (40) @(posedge axi_clk); repeat (20) @(posedge cnt_clk);
        rd(7'h40, v1); rd(7'h3C, v0);
        if (v1 !== 1 || v0 !== new_dut.latch_count) begin failures++; $display("FAIL: latch seq=%0d count=%0d", v1, v0); end
        else $display("ok: DMA-start latch reports count and sequence");

        if (failures == 0) $display("PPS_EQUIV_TEST_PASS");
        else $display("PPS_EQUIV_TEST_FAIL count=%0d", failures);
        $finish;
    end
    initial begin #20000000; $display("PPS_EQUIV_TEST_FAIL timeout"); $finish; end
endmodule
