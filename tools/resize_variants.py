"""resize_variants.py - tiny one-node ONNX models to find which Resize form Premiere's DirectML 1.9 accepts.
Writes build\\resize_tests\\*.onnx; run each with build\\tools\\ortrun.exe <model> dml.
"""
import os
import sys

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper

out_dir = sys.argv[1] if len(sys.argv) > 1 else os.path.join("build", "resize_tests")
os.makedirs(out_dir, exist_ok=True)
N, C, H, W = 1, 16, 28, 16  # like RVM's decoder input at 456x256 / 16


def save(name, nodes, inits, opset, out_shape, ir=6):
    x = helper.make_tensor_value_info("x", TensorProto.FLOAT, [N, C, H, W])
    y = helper.make_tensor_value_info("y", TensorProto.FLOAT, out_shape)
    g = helper.make_graph(nodes, name, [x], [y], initializer=inits)
    m = helper.make_model(g, opset_imports=[helper.make_opsetid("", opset)])
    m.ir_version = ir
    onnx.checker.check_model(m)
    onnx.save(m, os.path.join(out_dir, name + ".onnx"))


f32 = lambda name, v: numpy_helper.from_array(np.array(v, dtype=np.float32), name)
i64 = lambda name, v: numpy_helper.from_array(np.array(v, dtype=np.int64), name)
up = [N, C, H * 2, W * 2]

for mode in ["linear", "nearest"]:
    for ctm in ["pytorch_half_pixel", "half_pixel", "asymmetric", "align_corners"]:
        # opset 12: roi as an (empty) initializer, scales initializer - the form RVM uses
        save(f"op12_scales_{mode}_{ctm}",
             [helper.make_node("Resize", ["x", "roi", "scales"], ["y"], mode=mode, coordinate_transformation_mode=ctm)],
             [f32("roi", []), f32("scales", [1, 1, 2, 2])], 12, up)
# opset 12 with sizes instead of scales
save("op12_sizes_linear_half_pixel",
     [helper.make_node("Resize", ["x", "roi", "scales", "sizes"], ["y"], mode="linear", coordinate_transformation_mode="half_pixel")],
     [f32("roi", []), f32("scales", []), i64("sizes", up)], 12, up)
# opset 13: roi omitted ("" = not given)
save("op13_noroi_linear_half_pixel",
     [helper.make_node("Resize", ["x", "", "scales"], ["y"], mode="linear", coordinate_transformation_mode="half_pixel")],
     [f32("scales", [1, 1, 2, 2])], 13, up, ir=7)
# roi from a Constant node (as in RVM) instead of an initializer
save("op12_constroi_linear_half_pixel",
     [helper.make_node("Constant", [], ["roi"], value=f32("v", [])),
      helper.make_node("Resize", ["x", "roi", "scales"], ["y"], mode="linear", coordinate_transformation_mode="half_pixel")],
     [f32("scales", [1, 1, 2, 2])], 12, up)
# Alternative without Resize: ConvTranspose 2x bilinear (depthwise, fixed weights)
k = np.array([[0.25, 0.75, 0.75, 0.25]], dtype=np.float32)
kernel = (k.T @ k)[None, None].repeat(C, axis=0)  # [C,1,4,4]
save("convtranspose_bilinear_x2",
     [helper.make_node("ConvTranspose", ["x", "w"], ["y"], group=C, kernel_shape=[4, 4], strides=[2, 2], pads=[1, 1, 1, 1])],
     [numpy_helper.from_array(kernel, "w")], 12, up)
print("wrote", len(os.listdir(out_dir)), "models to", out_dir)
