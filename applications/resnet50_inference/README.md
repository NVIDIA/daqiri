# DAQIRI → TensorRT ResNet inference

End-to-end example: raw Ethernet RX with **config-based GPU reorder** (int8→fp16),
**SPSC-decoupled** RX producer / inference consumer, and TensorRT FP16 tensor-core
feature extraction.

## Primary setup: Spark-to-Spark (xhost)

| Role | Host | Config |
|------|------|--------|
| TX | `spark-stacked-01` (ncg-spark-0177) | `configs/resnet50_tx_spark_xhost.yaml` |
| RX+inference | `spark-stacked-02` (ncg-spark-7013) | `configs/resnet50_rx_spark_xhost.yaml` |

**One cable** p0↔p0 (a second cable is not used). Net prep:
`scripts/setup_spark_xhost_net.sh` on both hosts.

Start with the [single-port hardware loopback smoke](#single-port-hardware-loopback-smoke)
to check the pipeline on one host.

## Pipeline

```
TX host:  pcap / synthetic → pcap_tx_worker → wire (int8 samples + header seq)
RX host:  Raw ibverbs RX + GPU reorder (int8→fp16, packets_per_batch=4096)
       → rx_producer_worker → InferenceQueue (SPSC)
       → inference_consumer_worker → TrtRunner (fp16 in) → FeatureSink
```

One reordered burst is one contiguous fp16 NCHW batch `[32,3,224,224]`. TRT reads
`get_packet_ptr(burst, 0)` zero-copy.

## Build

```bash
# Container with TensorRT
BASE_IMAGE=torch BASE_TARGET=base-deps DAQIRI_ENGINE="ibverbs" scripts/build-container.sh

cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=ON \
  -DDAQIRI_BUILD_PYTHON=OFF -DDAQIRI_ENGINE="ibverbs" -DDAQIRI_BUILD_APPLICATIONS=ON
cmake --build build -j --target daqiri_resnet50_inference
```

## Data + ONNX

The shipped configs use one model path: signed int8 pixels on the wire are
converted by DAQIRI to fp16 before inference. The exporter writes an fp16
input/backbone and fp32 feature output. TensorRT 11 takes these types from the
ONNX graph; TensorRT 10 also sets its fp16 builder flag. The older
`inference.enable_int8` calibration mode remains available with TensorRT 10,
but TensorRT 11 rejects it during config parsing. It does not enable int8
compute merely to accept int8 pixels on the wire.

Build a new engine cache after changing the TensorRT version, GPU, or exported
model. The example's `.engine` files are generated for a deployment environment
and are not interchangeable model sources.

```bash
python3 applications/resnet50_inference/tools/export_resnet_onnx.py \
  --model resnet50 --output models/resnet50_features.onnx
# Delete stale engines so TRT rebuilds with FLOAT32 features (fp16 input unchanged).
rm -f models/resnet50_features.fp16in.engine models/resnet50_features.fp16in.*.engine

python3 applications/resnet50_inference/tools/prepare_cifar10_pcap.py \
  --num-images 256 --images-per-batch 32 --out data/cifar10_resnet.pcap
```

Geometry (defaults): 128 pkts/image × 1176 int8 B; batch = 32 images → 4096 pkts;
seq at bit_offset 128, width 16; signed int8 = pixel − 128.

## Run (xhost helper)

```bash
./applications/resnet50_inference/tools/run_resnet_xhost.sh --replay-once
# or sustained:
./applications/resnet50_inference/tools/run_resnet_xhost.sh --seconds 20
```

Manual:

```bash
# RX first (stacked-02)
sudo ./build/applications/resnet50_inference/daqiri_resnet50_inference \
  ./build/applications/resnet50_inference/configs/resnet50_rx_spark_xhost.yaml \
  --mode rx --replay-once --expected-images 256

# TX (stacked-01)
# p0 netdev name is det1 on these Sparks (enp1s0f0np0 elsewhere)
export ETH_DST_ADDR=$(ssh spark-stacked-02 cat /sys/class/net/det1/address)
sudo -E ./build/applications/resnet50_inference/daqiri_resnet50_inference \
  ./build/applications/resnet50_inference/configs/resnet50_tx_spark_xhost.yaml \
  --mode tx --replay-once --dataset data/cifar10_resnet.pcap
```

Expect: `kHALF` input binding, `set_reorder_cuda_stream OK`, per-class mean
features with CIFAR-10 class names, clean shutdown.

## Single-port hardware loopback smoke

Use one mlx5 port with the raw ibverbs engine. In the build copy of
`resnet50_hw_loopback.yaml`, set `daqiri.cfg.interfaces[0].address`
to its Linux interface name or PCIe BDF. Set `bench_tx[0].eth_dst_addr` to the
same port's MAC address, or pass `ETH_DST_ADDR` as shown for `det1`.
The NIC returns the frames internally without an external cable.

```bash
sudo ETH_DST_ADDR="$(cat /sys/class/net/det1/address)" \
  ./build/applications/resnet50_inference/daqiri_resnet50_inference \
  ./build/applications/resnet50_inference/configs/resnet50_hw_loopback.yaml \
  --replay-once --dataset data/cifar10_resnet.pcap --expected-images 256
```

Verify that the application reports all 256 images. An idle timeout can end
the run early even when the process exits successfully.

## Config keys (app `reorder:`)

The app `reorder:` block is the **single source of truth** for reorder geometry.
Do **not** hand-write `daqiri.cfg…rx.reorder_configs`; the app synthesizes it
from `reorder:` at startup (and errors if the YAML defines it directly).

| Key | Default | Meaning |
|-----|---------|---------|
| `reorder_name` | — | Name given to the synthesized reorder config |
| `output_type` | fp16 | `fp16` (int8→fp16 convert) or `int8` (passthrough) |
| `reorder_type` | gpu | Reorder engine type |
| `memory_region` | Reorder_RX_GPU | Output MR (must exist in `daqiri.cfg.memory_regions`) |
| `flow_ids` | RX flows | Flow IDs to reorder (defaults to all RX flow IDs) |
| `out_payload_len` | 1176 | Wire int8 bytes/packet |
| `output_slot_stride` | 2352 | fp16 bytes/slot (1176 for int8) |
| `packets_per_image` | 128 | Power of two |
| `images_per_batch` | 32 | Inference batch size (power of two) |
| `payload_byte_offset` | 64 | Header size before payload |
| `seq_bit_offset` / `seq_bit_width` | 128 / 12 | Header seq field. Every shipped config sets **16**; leave the 12-bit default only if `packets_per_batch` is small enough that `2^width` spans more than one batch |

`packets_per_batch` is derived as `packets_per_image × images_per_batch` and
written into the synthesized `reorder_configs`. `--images-per-batch` may shrink
the TRT batch afterward without changing the engine reorder window.

## Queue sizing vs. reorder batches

A reorder batch only reaches inference if it is delivered whole: a partially
flushed batch is truncated to whole images, so the image straddling the flush
boundary is lost. Three settings matter:

- `rx.queues[].timeout_us: 2000` — must stay **finite**. The accumulator fills
  by arrival order, and DAQIRI derives the batch id as `seq / packets_per_batch`.
  Without a timeout, one lost packet lets the next batch's first packet complete
  this one, shifting every subsequent batch by one packet for the rest of the run
  and misaligning image boundaries and labels. A finite timeout resyncs at the
  batch boundary instead. Trade-off: a flush landing mid-image drops the
  straggler packets, reported as `remainder_dropped`.
- `rx.queues[].batch_size` — a multiple of `packets_per_batch` (8192 for 4096),
  so a batch never straddles an RX burst boundary.
- `tx.queues[].batch_size` / `bench_tx.batch_size` — aligned to
  `packets_per_batch` (4096), so a gap between TX bursts falls on a batch
  boundary.

With those set, an xhost `--replay-once` run of 256 images delivers 8 whole
batches:

```text
rx_producer_worker: delivered_bursts=8 pushed_images=256 dropped_bursts=0 [queue_full=0 short_batch=0 info_failure=0 null_input=0]
rx_producer_worker: partial_bursts=0 partial_packets=0 early_flush_shortfall=0 remainder_dropped=0 info_failures=0 non_reordered_bursts=0 non_reordered_packets=0
```

See `docs/tutorials/daqiri-resnet-inference.md`.
