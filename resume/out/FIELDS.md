# Resume Part 1: 構造体フィールド一覧 (`saved / rebuilt / host only`)

対象ブランチ: `hamachi-next` (`henge-next`, Android arm64)。
すべての保存処理は `core/state_io.h` による明示的フィールド単位のリトルエンディアン直列化であり、ポインタ・mutex・condvar・スレッドを含む構造体の `memcpy` は一切行っていない。

---

## Core (`core/sysreg.h`, `core/cpu.h`, `core/machine.h`)

### `HvVclock`
| struct | field | status | why |
|---|---|---|---|
| `HvVclock` | `seq` | host only | seqlock 世代カウンタ（ロックフリー読出し同期用） |
| `HvVclock` | `h0` | rebuilt | ロード時に現在のホスト `mach_absolute_time()` で再アンカー |
| `HvVclock` | `g0` | saved | `hv_clock_save` で現在の `hv_counter()` として保存し復元 |
| `HvVclock` | `rate` | saved | `HV_K_VCLOCK` 時レート（0 時は 256）。`64..4096` を検証 |

### `HvTlbEntry`
| struct | field | status | why |
|---|---|---|---|
| `HvTlbEntry` | `read_tag` | rebuilt | ソフトウェア TLB タグ。ロード後に全フラッシュ |
| `HvTlbEntry` | `write_tag` | rebuilt | 同上 |
| `HvTlbEntry` | `exec_tag` | rebuilt | 同上 |
| `HvTlbEntry` | `addend` | host only | ホスト仮想アドレス差分（プロセス固有） |

### `HvCpu`
| struct | field | status | why |
|---|---|---|---|
| `HvCpu` | `x[31]` | saved | 汎用レジスタ X0..X30 |
| `HvCpu` | `sp` | saved | 現在の EL/SPSel の SP |
| `HvCpu` | `pc` | saved | プログラムカウンタ |
| `HvCpu` | `nzcv` | saved | PSTATE.NZCV |
| `HvCpu` | `exit_routine` | host only | `hv_exit` 関数アドレス |
| `HvCpu` | `spill[4]` | host only | JIT 一時退避スロット |
| `HvCpu` | `exit_reason` | rebuilt | ロード後 0 にリセット |
| `HvCpu` | `exit_insn` | host only | 直近 exit 命令の一時情報 |
| `HvCpu` | `v[32]` | saved | FP/SIMD レジスタ Q0..Q31（下位/上位 u64） |
| `HvCpu` | `fpcr` | saved | FPCR（`park()`/`unpark()` で `hv_fp_leave`/`hv_fp_enter` 同期） |
| `HvCpu` | `fpsr` | saved | FPSR（同上） |
| `HvCpu` | `helper_routine` | host only | `hv_helper_entry` 関数アドレス |
| `HvCpu` | `helper_ret` | host only | helper 戻り先ホストアドレス |
| `HvCpu` | `tpidr_el0`, `tpidrro_el0`, `tpidr_el1` | saved | スレッドポインタ系システムレジスタ |
| `HvCpu` | `elr_el1`, `spsr_el1`, `sp_el0`, `daif`, `sp_el1`, `pstate_extra` | saved | 例外復帰・バンク SP・PSTATE 状態 |
| `HvCpu` | `sctlr_el1`, `esr_el1`, `far_el1` | saved | 制御・例外ステータス・フォルトアドレス |
| `HvCpu` | `exit_req` | rebuilt | スレッド間 kick フラグ（ロード後 0） |
| `HvCpu` | `el0_cnt` | rebuilt | `cntkctl_el1 & 3` のキャッシュ。ロード時に再計算 |
| `HvCpu` | `last_stub` | rebuilt | 直近チェインスロット（ロード後 0） |
| `HvCpu` | `ijc` | host only | `m->percpu[index].ijc` へのホストポインタ |
| `HvCpu` | `ijc_salt[2]` | rebuilt | ロード後 `{0, 1ull<<48}` + `hv_ijc_switch` で初期化 |
| `HvCpu` | `miss_site` | rebuilt | 診断用 PC（ロード後 0） |
| `HvCpu` | `excl_addr`, `excl_size`, `excl_val[2]` | rebuilt | 排他モニタ。ロード時にクリア（`excl_addr = ~0ull`） |
| `HvCpu` | `spsel` | saved | PSTATE.SPSel（`<= 1` を検証） |
| `HvCpu` | `host_sp` | host only | JIT 実行中のホストスタック退避 |
| `HvCpu` | `lines_ptr` | host only | `&pc_state->irq_line` ポインタ |
| `HvCpu` | `helper_thunk`, `chain_thunk`, `ijc_thunk`, `xjump_thunk`, `cold_helper_thunk`, `chain_idx_thunk`, `ret_miss_thunk`, `ijc_miss_thunk` | host only | ホスト thunk アドレス |
| `HvCpu` | `refill_ret`, `helper_came_from` | host only | JIT 一時戻りアドレス |
| `HvCpu` | `ijc_tab[16]` | host only | `pc_state->ijc` 内テーブルへのホストポインタ |
| `HvCpu` | `gaddend[4]` | host only | グループメモリアクセス用一時ホスト addend |
| `HvCpu` | `slots_ptr`, `slot_target_ptr`, `jit_base` | host only | `HvMachine` 管理領域のホストポインタ |
| `HvCpu` | `ret_salt[2]` | rebuilt | `hv_ret_clear` で再初期化 |
| `HvCpu` | `vdelta` | rebuilt | `HV_SHARE` スライド（ロード後 0） |
| `HvCpu` | `tcr_el1`, `ttbr0_el1`, `ttbr1_el1`, `par_el1`, `contextidr_el1`, `cpacr_el1`, `vbar_el1`, `cntkctl_el1` | saved | MMU・例外・カウンタ制御システムレジスタ |
| `HvCpu` | `tlb[HV_TLB_SIZE * 4]` | rebuilt | ソフトウェア TLB（ロード後に全フラッシュ） |
| `HvCpu` | `ret_pad[...]` | host only | アライメント用パディング |
| `HvCpu` | `ret_tab[16][HV_RET_TAB_BYTES]` | rebuilt | 戻り予測テーブル（`hv_ret_clear` で空化） |
| `HvCpu` | `m`, `pc_state` | host only | `HvMachine` / `HvPerCpu` へのバックポインタ |
| `HvCpu` | `el` | saved | CurrentEL（`<= 1` を検証） |
| `HvCpu` | `mair_el1`, `amair_el1`, `afsr0_el1`, `afsr1_el1`, `mdscr_el1`, `csselr_el1`, `actlr_el1` | saved | アーキテクチャ制御レジスタ |
| `HvCpu` | `sctlr_seen`, `timer_due` | rebuilt | キャッシュ/次回ホストタイマ期限（ロード後 `hv_timer_update` で再計算） |
| `HvCpu` | `user_fills`, `nuser_fills`, `kernel_fills`, `nkernel_fills` | rebuilt | TLB 記入ログ（`nkernel_fills = HV_KERNEL_FILLS + 1` で全フラッシュ強制） |
| `HvCpu` | `asid_log`, `nasid_log`, `asid_cid[65536]`, `cid_asid[65536]`, `asid_base[65536]`, `next_cid`, `kernel_gen` | rebuilt | IJC/ASID キャッシュ管理（ロード後初期化） |
| `HvCpu` | `ttbr0_changed_at` | host only | `HV_SWITCH_FLUSH` 統計・ヒューリスティック時刻（ロード後 0） |
| `HvCpu` | `cntv_ctl`, `cntv_cval`, `cntp_ctl`, `cntp_cval`, `cntvoff` | saved | Generic Timer レジスタ |
| `HvCpu` | `mpidr` | saved | MPIDR_EL1 |
| `HvCpu` | `index` | saved | CPU インデックス（対象 `cpu->index` と一致検証） |
| `HvCpu` | `icount` | saved | ブロック実行カウンタ |
| `HvCpu` | `halted` | saved | 停止状態フラグ |
| `HvCpu` | `off` | saved | PSCI 電源オフ状態（`0` または `1` を検証） |
| `HvCpu` | `parked_off` | host only | ホスト待機同期フラグ |
| `HvCpu` | `isb_seq` | rebuilt | ロード後 0 にリセット |

### `HvRam` / `HvMmio` / `HvBlock` / `HvTlbStash` / `HvPerCpu` / `HvMachine` / `HvStats`
| struct | field | status | why |
|---|---|---|---|
| `HvRam` | `pa`, `size`, `readonly`, `pages_log2`, `npages` | host only | 起動時固定メモリ配置 |
| `HvRam` | `host` | saved | ゲスト RAM 本体は `host/state.c` が 16 KB ページ run / 4 MB チャンク O_DIRECT で保存 |
| `HvRam` | `code_pages`, `page_gen`, `code_mask`, `code_wstart`, `code_wend`, `code_spared`, `whint`, `ijc_va`, `xhead`, `cva` | rebuilt | 翻訳キャッシュメタデータ。`hv_machine_reset_after_load` で全ゼロ化 |
| `HvMmio` | 全フィールド (`pa`, `size`, `opaque`, `read`, `write`, `name`, `self_locked`) | host only | 静的 MMIO 登録テーブル（各デバイス自身が保存） |
| `HvBlock` | 全フィールド (`va`, `pa`, `code`, `next`, `ventry`, `jit_gen`, `flags`, `gen`, `pg`, `ninsns`, `ram`, `maker`, `shared`, `keep`, `seq`) | rebuilt / host only | 翻訳ブロックは保存せずロード後 `hv_flush_blocks` で全破棄 |
| `HvTlbStash` | `ttbr0`, `gen`, `saved_gen`, `n`, `used` | rebuilt | ロード後 0 クリア |
| `HvTlbStash` | `slot`, `ent` | host only | ホスト確保バッファを再利用 |
| `HvPerCpu` | `irq_line`, `fiq_line` | rebuilt | GIC 状態ロード後の `hv_gicv3_update` で再計算 |
| `HvPerCpu` | `ijc`, `ijc_pages`, `ijc_keyed`, `ijc_keyed_count`, `ijc_tables_used`, `ucode`, `ucode_count`, `cid_chunks`, `last_fill`, `ijc_hint`, `jc`, `stash`, `stash_clock` | rebuilt | 分岐・ブロック・TLB キャッシュ。ロード後全ゼロ化 |
| `HvPerCpu` | `wake_pending`, `req_flags`, `nreq`, `req[64]`, `nijc_page`, `ijc_page[16]` | rebuilt | ロード後 0 クリア（mutex 保持下） |
| `HvPerCpu` | `wake_mu`, `wake_cv`, `req_mu`, `req_seq`, `ack_seq`, `active`, `tlb_live`, `ack_waiters`, `walk_seq`, `walk_page[8]`, `ijc_seq` | host only | ホスト同期・競合検出用（`ack_seq = req_seq` 同期） |
| `HvMachine` | `ram[8]` | rebuilt | 配置はホスト固定、メタデータ全ゼロ化 |
| `HvMachine` | `nram`, `main_ram`, `mmio[48]`, `nmmio`, `max_blocks`, `max_slots`, `max_cold_sites`, `gic`, `tick`, `timer_tick`, `tick_opaque`, `icc_read`, `icc_write`, `stop_pc`, `stop_hook`, `stop_pc2`, `gen_checks`, `trace`, `log`, `slow_mem`, `stat_slow_mem`, `access_pc`, `watch_va`, `watch_pa`, `stats`, `chain`, `cpu`, `cpus`, `ncpus`, `big_lock_on`, `dev_mu`, `tr_mu`, `stw_mu`, `stw_cv`, `stw_active`, `big_mu`, `big_cv`, `big_next`, `big_serving`, `stats_interval`, `prof`, `prof_head`, `prof_tail` | host only | ホスト構成・コールバック・同期プリミティブ・統計 |
| `HvMachine` | `switch_flush_pc[8]` | rebuilt | ロード後ゼロ化（別スライド混入防止） |
| `HvMachine` | `jit`, `hash`, `blocks`, `nblocks`, `flush_pending`, `jit_gen`, `code_seq`, `slots`, `slot_site`, `slot_stub`, `slot_cond`, `slot_xa`, `slot_xpa`, `xnext`, `nxchained`, `nslots`, `slot_target`, `cold_sites`, `seg_csites`, `kseg_csites`, `grp_patches`, `ngrp_patches`, `nseg`, `seg_cur`, `seg_slots`, `seg_words`, `seg_used`, `seg_filled`, `seg_nslots`, `seg_ncsites`, `keep_base`, `keep_end`, `keep_used`, `keep_gen`, `nkseg`, `kseg_cur`, `kseg_slots`, `kseg_words`, `kseg_filled`, `kseg_nslots`, `kseg_ncsites`, `vclock_wfi_ticks` | rebuilt | ロード後 `hv_flush_blocks` と `hv_machine_reset_after_load` で再構築・リセット |
| `HvStats` | 全フィールド | host only | プロファイリング・診断カウンタ群 |

---

## Platform Devices (`gicv3`, `pl011`, `pl031`, `pl061`, `aes`, `cfg`, `bdif`, `vmapple`)

| struct | field | status | why |
|---|---|---|---|
| `HvGicActive` | `intid`, `prio`, `group` | saved | 優先度ドロップスタック（`0..depth-1` 保存、残りは 0） |
| `HvGicCpu` | `group[32]`, `grpmod[32]`, `enabled[32]`, `latch[32]`, `level[32]`, `active[32]`, `priority[32]`, `edge[32]`, `waker`, `pmr`, `bpr0`, `bpr1`, `icc_ctlr`, `igrpen0`, `igrpen1`, `sre`, `ap0r`, `ap1r`, `stack[32]`, `depth` | saved | バンク化 SGI/PPI および CPU インタフェース全状態（`depth <= 32` 検証） |
| `HvGic` | `m`, `mu` | host only | マシンポインタ・再帰 mutex |
| `HvGic` | `ctlr`, `group[]`, `grpmod[]`, `enabled[]`, `latch[]`, `level[]`, `active[]`, `priority[]`, `edge[]`, `route[]`, `cpu[]` | saved | ディストリビュータ/SPI・各 CPU 状態（`ncpus` 一致検証） |
| `HvGic` | `spi_on[]` | rebuilt | ロード時に `enabled[32..]` から再構築 |
| `HvPl011` | `gic`, `intid`, `output`, `output_opaque` | host only | 配線情報・ホスト TX コールバック |
| `HvPl011` | `cr`, `lcr`, `ibrd`, `fbrd`, `ifls`, `imsc`, `ris`, `dmacr`, `rx[64]`, `rx_head`, `rx_count` | saved | UART レジスタと RX FIFO（`rx_head < 64`, `rx_count <= 64` 検証） |
| `HvPl031` | `gic`, `intid` | host only | 配線情報 |
| `HvPl031` | `offset`, `mr`, `imsc`, `ris` | saved | 実時刻は `time(NULL) + offset` で再開後も現在時刻を表示 |
| `HvPl061` | `gic`, `intid`, `mu`, `log` | host only | 配線情報・mutex・ログ設定 |
| `HvPl061` | `data`, `dir`, `isense`, `ibe`, `iev`, `im`, `istate`, `afsel`, `input`, `old_in` | saved | GPIO 全レジスタ・エッジ検出用前回入力 |
| `HvAesKey` | `len`, `key[32]` | saved | キー長（`<= 32` 検証）・鍵バイト |
| `HvAes` | `m`, `gic`, `intid` | host only | 配線情報 |
| `HvAes` | `status`, `q_status`, `irq_status`, `irq_enable`, `watermark`, `flag_info`, `fifo[9]`, `fifo_idx`, `key[2]`, `iv[4][4]`, `encrypt`, `cbc` | saved | AES エンジン全状態（`fifo_idx <= 9`, `encrypt`/`cbc` ∈ `{0,1}` 検証） |
| `VMAppleCfg` | 全フィールド（`version`..`soc_name`） | saved | 1 MB `CFG_WINDOW` の非ゼロ 4 KB ページ群として保存（`rng_state` 含む） |
| `HvCfgParams` | 全フィールド | host only | 起動時生成パラメータ（`VMAppleCfg` に展開済み） |
| `HvBdifUsbQ` | `pending`, `done` | saved | 未完了チェイン PA と完了フラグ（`done` ∈ `{0,1}`） |
| `HvBdif` | `m`, `root`, `aux`, `usb` | host only | 機器・ディスクポインタ |
| `HvBdif` | `usb_qsel`, `usb_irq`, `usb_q[2]` | saved | USB チャネル選択・割込・キュー状態 |
| `AvpRegs` | `name`, `log` | host only | デバッグ名・ログフラグ |
| `AvpRegs` | `regs[0x10000]` | saved | `avp_ctrr` / `avp_sealed` の非ゼロ 4 KB ページ群 |
| `HvVmapple` | `avp_rtc[8]`, `panic_events` | saved | `avp-rtc` 制御レジスタと直近 pvpanic 値 |
| `HvVmapple` | `m`, `cpu`, `ncpus`, `gic`, `uart`, `rtc`, `gpio`, `pcie`, `bdif`, `aes`, `avp_ctrr`, `avp_sealed`, `pvg`, `aux_blk`, `root_blk`, `net`, `snd`, `balloon`, `keyboard`, `mouse`, `usb`, `vusb`, `cfg`, `rom`, `ram`, `ram_size`, `ram_fd`, `poll` | host only | ボード構成ポインタ・コールバック（各子デバイス・ROM・RAM が個別に保存） |

---

## PCIe / Virtio / Network (`pcie`, `virtio`, `virtio_blk`, `virtio_net`, `net_slirp`)

| struct | field | status | why |
|---|---|---|---|
| `HvPciDev` | `bus`, `opaque`, `bar_read`, `bar_write` | host only | バス・コールバックポインタ |
| `HvPciDev` | `slot`, `config[4096]`, `intx` | saved | スロット一致・`intx` ∈ `{0,1}` を検証 |
| `HvPciDev` | `wmask[256]`, `bar_size[6]`, `bar64[6]` | rebuilt | 作成時固定のマスク/BAR 属性 |
| `HvPcie` | `m`, `gic`, `intx_base`, `dev[32]`, `mmio_base`, `mmio_size` | host only | 静的構成 |
| `HvPcie` | `line_count[32]` | rebuilt | `hv_pcie_rebuild_lines` が各スロットの `intx` から再計算 |
| `HvPcie` | `bridge` | saved | ホストブリッジ `HvPciDev` |
| `HvVirtq` | `size`, `enabled`, `last_avail`, `desc`, `avail`, `used`, `out[HV_VIRTQ_MAX_SIZE]` | saved | virtqueue 状態（`size <= HV_VIRTQ_MAX_SIZE`, `enabled/out` ∈ `{0,1}`） |
| `HvVirtqSeg` | `addr`, `len`, `write` | saved | セグメント記述子（`write` ∈ `{0,1}`） |
| `HvVirtqElem` | `head`, `nseg`, `seg[0..nseg-1]` | saved | 要素（未使用 `seg[nseg..]` はロード時ゼロ化） |
| `HvVirtio` | `pci`, `features`, `driver_features`, `dfsel`, `gfsel`, `status`, `isr`, `config_gen`, `qsel`, `nq`, `q[0..nq-1]`, `config_len`, `config[0..config_len-1]` | saved | `features == v->features`, `(df & ~features) == 0`, `nq == v->nq` 検証 |
| `HvVirtio` | `m`, `notify`, `config_write`, `config_read`, `dev` | host only | ホストポインタ・コールバック |
| `HvVblkReq` | `e`, `q`, `written`, `done`, `pushed` | rebuilt | 静止後に保存するためロード時クリア |
| `HvVirtioBlk` | `vio`, `requests`, `errors` | saved | `hv_virtio_blk_save` で idle を強制、`load` でも idle 確認 |
| `HvVirtioBlk` | `ring`, `submitted`, `completed`, `claimed`, `inflight`, `winflight`, `fence`, `wfence`, `published` | rebuilt | ロード時 0 リセット（worker 静止済み） |
| `HvVirtioBlk` | `disk`, `mu`, `cv`, `done_cv`, `nworkers`, `worker[]` | host only | ディスクハンドル・ワーカースレッド同期 |
| `HvVirtioNet` | `vio`, `tx_frames`, `rx_frames`, `rx_dropped` | saved | デバイス状態・フレームカウンタ |
| `HvVirtioNet` | `transmit`, `opaque`, `link_bounce`, `link_bounce_deadline` | host only | ホスト送信フック・再開後リンクバウンス制御 |
| `Frame` / `Queue` / `Timer` (`net_slirp.c`) | 全フィールド | host only | `libslirp` は破棄して新規作成（`hv_net_reset`） |

---

## Sound / Input / Balloon / USB / xHCI (`virtio_snd`, `virtio_input`, `virtio_balloon`, `virtio_usb`, `xhci`)

| struct | field | status | why |
|---|---|---|---|
| `HvVirtioSndBackend` | `start`, `stop`, `opaque`, `rx_start`, `rx_stop` | host only | ホスト音声コールバック |
| `HvVirtioSnd` | `vio`, `channels`, `format`, `rate`, `frame_bytes`, `rate_hz`, `buffer_bytes`, `period_bytes`, `prepared`, `running`, `written`, `consumed`, `pending[phead..ptail]`, `pending_end[phead..ptail]`, `phead`, `pcopy`, `ptail`, `underruns`, `xfers`, および `rx_*` 対応フィールド | saved | 出力/キャプチャ全状態とリング内の未読スライス（ラップ対応）を保存 |
| `HvVirtioSnd` | `backend_active`, `rx_backend_active`, `clock_start_ns`, `clock_start_consumed`, `rx_clock_start_ns`, `rx_clock_start_bytes` | rebuilt | ロード時 0/再アンカー、`hv_virtio_snd_resume` でバックエンド再開 |
| `HvVirtioSnd` | `backend` | host only | ホスト音声バックエンド |
| `HvVirtioInput` | `vio`, `kind`, `ring[head..tail]`, `delivered`, `dropped` | saved | `kind` 一致・`count <= HV_VINPUT_RING` 検証 |
| `HvVirtioInput` | `head`, `tail` | rebuilt | ロード時に `0..count` に正規化 |
| `HvVirtioInput` | `mu` | host only | mutex |
| `HvVirtioBalloon` | `vio`, `target`, `applied`, `inflated_pfns`, `deflated_pfns`, `given_back`, `taken_back`, `partial`, `out_of_ram`, `failed`, `told_pattern` | saved | バルーン目標・統計。解放済みページ自体は RAM ホールとして維持 |
| `HvVirtioBalloon` | `ram`, `ram_pa`, `ram_size`, `ram_fd` | host only | ホスト RAM マッピング情報 |
| `HvVusbMsg` | `type`, `ep`, `len`, `data` (内容) | saved | `has_data` と実データバイト列を保存（`len <= 16 MiB`） |
| `HvVirtioUsb` | `vio`, `out[out_head..out_tail]`, `in[in_head..in_tail]`, `session`, `online`, `pci_on`, `rom_on` | saved | 一時配列に全 `malloc` 後にスワップし OOM 時も非破壊 |
| `HvVirtioUsb` | `out_head`, `out_tail`, `in_head`, `in_tail` | rebuilt | ロード時 `0..count` に正規化 |
| `HvVirtioUsb` | `mu`, `cv`, `log` | host only | 同期プリミティブ・ログ設定 |
| `HvTouchPoint` | `id`, `state`, `x`, `y` | host only | `hv_xhci_touch` の一時引数構造体 |
| `HvXhciRing` | `dequeue`, `ccs` | saved | TRB リング位置・cycle bit（`ccs` ∈ `{0,1}`） |
| `HvXhciIntr` | `iman`, `imod`, `erstsz`, `erstba`, `erdp`, `seg_base`, `seg_size`, `seg_index`, `index`, `pcs`, `held[hhead..htail]` | saved | `pcs` ∈ `{0,1}`, `seg_size == 0 || index < seg_size`, `hcount <= HV_XHCI_HELD` |
| `HvXhciIntr` | `hhead`, `htail` | rebuilt | ロード時 `0..hcount` に正規化 |
| `HvXhciDev` | `slot`, `ep[32]`, `ep_running[32]`, `configured`, `reports[rhead..rtail]`, `tail_moves`, `state[64]` | saved | `slot <= HV_XHCI_SLOTS`, `rcount <= HV_XHCI_REPORTS` |
| `HvXhciDev` | `rhead`, `rtail` | rebuilt | ロード時 `0..rcount` に正規化 |
| `HvXhci` | `pci`, `usbcmd`, `usbsts`, `dnctrl`, `config`, `dcbaap`, `cmd`, `cmd_running`, `portsc[3]`, `intr[4]`, `slot_used[9]`, `slot_dev[9]`, `dev[3]`, `touch_w_mm`, `touch_h_mm`, `delivered` | saved | コントローラ・スロット・デバイス全状態 |
| `HvXhci` | `reset_end[3]` | saved (相対) | `mach_absolute_time()` からの残り tick `(active, rem)` として保存し再アンカー |
| `HvXhci` | `m`, `mu` | host only | マシンポインタ・mutex |

---

## Graphics (`devices/pvg_lite.c`)

| struct / global | field | status | why |
|---|---|---|---|
| `HvPvgLite` | `m`, `gic`, `mu`, `gfx_irq`, `iosfc_irq`, `log`, `display_lock`, `layer`, `layer_lock`, `layer_set`, `tally`, `metal`, `metal_tried` | host only | ホスト配線・ロック・描画サーフェス・Part 2 GPU ハンドル |
| `HvPvgLite` | `regs[1024]`, `io_regs[8]`, `root_rp`, `status`, `disp_status`, `chan_pending`, `root_pending`, `iosfc_pending`, `display_pa`, `display_seq`, `swaps`, `submitted[16]`, `barrier_waits[16]`, `barriers`, `barrier_drains`, `barrier_retries`, `barrier_timeouts`, `task_root[512]`, `task_objects[512]`, `task_placement[512]`, `task_objects_len[512]`, `desc_kind`, `stamps_pending` | saved | グラフィックスレジスタ・タスクテーブル・バリア状態（非 Android では `task_objects_len` を 0 埋めしワイヤ形式を統一） |
| `HvPvgLite` | `draining`, `obj_seen`, `counts`, `execs`, `bad`, `last_tally` | rebuilt | 再入ガードおよび `HV_PVG_TALLY` 統計（ロード時ゼロ化） |
| static global | `display_w`, `display_h`, `display_mm_w`, `display_mm_h` | saved | 画面解像度・物理サイズ（ヘッダの `screen_w`/`screen_h` と一致検証） |
