"""rvm_dml.py - rewrite the RVM ONNX model so Premiere 2023's DirectML (1.9) can run it.

Findings (tools\\resize_variants.py + build\\tools\\ortrun.exe): Premiere's DirectML rejects EVERY form of the
ONNX Resize operator, but runs ConvTranspose. RVM uses Resize in three places:
  1. Resize_3: shrinks the input by `downsample_ratio`        -> removed; BgBlur feeds the small picture itself
  2. Resize_190/220/250/280: decoder 2x bilinear upsampling  -> exact replacement: edge Pad + depthwise
                                                                ConvTranspose (bilinear weights) + crop
  3. Resize_332/346: the "deep guided filter" edge refiner     -> cut off; BgBlur's own guided upscale refines

Result model:
  inputs : src_small [N,3,h,w] (the frame at RVM's internal size, ~256 px short side), r1i..r4i
  outputs: pha_small [N,1,h,w] (mask 0..1 at that size), r1o..r4o

Usage:
  build\\pyenv\\Scripts\\python.exe tools\\rvm_dml.py models\\rvm_mobilenetv3_fp32.onnx models\\rvm_mobilenetv3_fp32_dml.onnx
Also writes <out>_ref.onnx: identical cut model but with the original Resize nodes, for exactness tests (CPU only).
"""
import sys

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper, shape_inference

SMALL = "389"         # Resize_3 output = picture at RVM's internal size
PHA_RAW = "754"       # Split_295 second output = mask before the refiner (not yet clipped)
DECODER_RESIZES = ["Resize_190", "Resize_220", "Resize_250", "Resize_280"]


def cut_model(model):
    """Remove Resize_3 (new input src_small) and the refiner (new output pha_small)."""
    g = model.graph
    for name in ["Resize_3"]:
        if not any(n.name == name for n in g.node):
            sys.exit(f"unexpected model: {name} not found")
    split = next(n for n in g.node if n.name == "Split_295")
    if list(split.output)[1] != PHA_RAW:
        sys.exit("unexpected model: Split_295 does not produce the mask")

    for n in g.node:
        for i, x in enumerate(n.input):
            if x == SMALL:
                n.input[i] = "src_small"

    # pha_small = clip(754, 0, 1)
    g.initializer.extend([numpy_helper.from_array(np.array(0.0, np.float32), "pha_min"),
                          numpy_helper.from_array(np.array(1.0, np.float32), "pha_max")])
    g.node.append(helper.make_node("Clip", [PHA_RAW, "pha_min", "pha_max"], ["pha_small"], name="Clip_pha_small"))

    new_inputs = [helper.make_tensor_value_info("src_small", TensorProto.FLOAT, ["batch", 3, "height", "width"])]
    new_inputs += [i for i in g.input if i.name in ("r1i", "r2i", "r3i", "r4i")]
    del g.input[:]
    g.input.extend(new_inputs)

    outs = {o.name: o for o in g.output}
    new_outputs = [helper.make_tensor_value_info("pha_small", TensorProto.FLOAT, ["batch", 1, "height", "width"])]
    new_outputs += [outs[n] for n in ("r1o", "r2o", "r3o", "r4o")]
    del g.output[:]
    g.output.extend(new_outputs)
    prune(model)


def prune(model):
    """Drop nodes / initializers that no output depends on."""
    g = model.graph
    needed = {o.name for o in g.output}
    keep = []
    for n in reversed(list(g.node)):
        if any(o in needed for o in n.output):
            keep.append(n)
            needed.update(x for x in n.input if x)
    keep.reverse()
    del g.node[:]
    g.node.extend(keep)
    inits = [i for i in g.initializer if i.name in needed]
    del g.initializer[:]
    g.initializer.extend(inits)
    vi = [v for v in g.value_info if v.name in needed]
    del g.value_info[:]
    g.value_info.extend(vi)


def channels_of(model, tensor):
    m = shape_inference.infer_shapes(model)
    for v in list(m.graph.value_info) + list(m.graph.input) + list(m.graph.output):
        if v.name == tensor:
            d = v.type.tensor_type.shape.dim[1]
            if d.HasField("dim_value"):
                return d.dim_value
    sys.exit(f"cannot determine channel count of {tensor}")


def replace_decoder_resizes(model):
    """Resize x2 (linear, half pixel) == edge-pad 1, depthwise ConvTranspose(k=[.25,.75,.75,.25], s=2, p=1), crop 2."""
    g = model.graph
    k = np.array([[0.25, 0.75, 0.75, 0.25]], dtype=np.float32)
    k2 = k.T @ k
    g.initializer.extend([
        numpy_helper.from_array(np.array([0, 0, 1, 1, 0, 0, 1, 1], np.int64), "up2_pads"),
        numpy_helper.from_array(np.array([2, 2], np.int64), "up2_crop_start"),
        numpy_helper.from_array(np.array([-2, -2], np.int64), "up2_crop_end"),
        numpy_helper.from_array(np.array([2, 3], np.int64), "up2_crop_axes"),
    ])
    nodes = list(g.node)
    for name in DECODER_RESIZES:
        idx = next(i for i, n in enumerate(nodes) if n.name == name)
        r = nodes[idx]
        x, y = r.input[0], r.output[0]
        c = channels_of(model, x)
        w = f"{name}_bilinear_w"
        g.initializer.append(numpy_helper.from_array(np.repeat(k2[None, None], c, axis=0), w))
        repl = [
            helper.make_node("Pad", [x, "up2_pads"], [f"{name}_padded"], mode="edge", name=f"{name}_pad"),
            helper.make_node("ConvTranspose", [f"{name}_padded", w], [f"{name}_up"], group=c,
                             kernel_shape=[4, 4], strides=[2, 2], pads=[1, 1, 1, 1], name=f"{name}_convT"),
            helper.make_node("Slice", [f"{name}_up", "up2_crop_start", "up2_crop_end", "up2_crop_axes"], [y],
                             name=f"{name}_crop"),
        ]
        nodes[idx:idx + 1] = repl
        print(f"  {name}: {c} channels -> Pad(edge) + ConvTranspose + Slice")
    del g.node[:]
    g.node.extend(nodes)
    prune(model)


def main(src_path, dst_path):
    ref = onnx.load(src_path)
    cut_model(ref)
    onnx.checker.check_model(ref)
    ref_path = dst_path.replace(".onnx", "_ref.onnx")
    onnx.save(ref, ref_path)
    print(f"reference (cut, original Resize nodes): {len(ref.graph.node)} nodes -> {ref_path}")

    model = onnx.load(ref_path)
    replace_decoder_resizes(model)
    left = [n.name for n in model.graph.node if n.op_type == "Resize"]
    if left:
        sys.exit(f"Resize nodes left: {left}")
    onnx.checker.check_model(model)
    onnx.save(model, dst_path)
    print(f"DirectML model: {len(model.graph.node)} nodes, no Resize -> {dst_path}")
    print("inputs :", [i.name for i in model.graph.input])
    print("outputs:", [o.name for o in model.graph.output])


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    main(sys.argv[1], sys.argv[2])
