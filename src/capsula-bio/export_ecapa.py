#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
# -*- coding: utf-8 -*-
"""Экспорт ECAPA-TDNN (SpeechBrain, ONNX) в компактный файл ecapa.bin для capsula-bio (чистый C).

Вход: ONNX-модель vedk00/ecapa-voxceleb-speaker-embedding-onnx (вход — fbank [batch, frames, 80]).
  1. фиксирует длину входа FRAMES кадров (длина фразы = 1.0) и отдаёт граф ONNX Runtime на базовую
     оптимизацию: служебные узлы формы сворачиваются в константы;
  2. снимает формы промежуточных тензоров и эталонные значения (golden.npz — проверка C-исполнителя);
  3. пишет ecapa.bin: узлы (операция, входы, целые/вещественные параметры, выход), затем тензоры:
     промежуточные (только форма), константы: веса свёрток int8 с масштабом на канал,
     прочие float32, int64, bool.

    export_ecapa.py model.onnx out_dir
"""
import json, os, struct, sys
import numpy as np
import onnx
import onnxruntime as ort
from onnx import helper, numpy_helper, TensorProto

FRAMES = 200			# 2 с: записи короче «закольцовываются», длиннее — обрезаются
OPS = ['Conv', 'Relu', 'Pad', 'Slice', 'Add', 'Mul', 'Sub', 'Div', 'Pow', 'ReduceSum', 'Concat', 'Unsqueeze',
       'Squeeze', 'Transpose', 'Sigmoid', 'Tanh', 'Clip', 'Sqrt', 'Tile', 'Where', 'Softmax', 'BatchNormalization']


def attrs(node):
    return {a.name: helper.get_attribute_value(a) for a in node.attribute}


def iattr(a, name, default):
    v = a.get(name, default)
    return [int(x) for x in (v if hasattr(v, '__len__') and not isinstance(v, str) else [v])]


def main():
    src, out_dir = sys.argv[1], sys.argv[2]
    os.makedirs(out_dir, exist_ok=True)
    m = onnx.load(src)
    m.ir_version = 8
    feat_in = helper.make_tensor_value_info('features', TensorProto.FLOAT, [1, FRAMES, 80])
    lens = numpy_helper.from_array(np.array([1.0], np.float32), 'feature_lens')
    so = ort.SessionOptions(); so.log_severity_level = 3
    ref_sess = ort.InferenceSession(m.SerializeToString(), so, providers=['CPUExecutionProvider'])
    ref = ref_sess.run(
        None, {'features': np.random.RandomState(0).randn(1, FRAMES, 80).astype(np.float32), 'feature_lens': np.array([1.0], np.float32)})[0]

    # 1. базовая оптимизация ONNX Runtime при фиксированных размерах входа
    g = helper.make_graph(list(m.graph.node), 'g', [feat_in], list(m.graph.output), list(m.graph.initializer) + [lens])
    m2 = helper.make_model(g, opset_imports=list(m.opset_import)); m2.ir_version = 8
    so.graph_optimization_level = ort.GraphOptimizationLevel.ORT_ENABLE_BASIC
    opt_path = os.path.join(out_dir, 'ecapa_optimized.onnx')
    so.optimized_model_filepath = opt_path
    ort.InferenceSession(m2.SerializeToString(), so, providers=['CPUExecutionProvider'])
    opt = onnx.load(opt_path)
    nodes, init = list(opt.graph.node), {t.name: numpy_helper.to_array(t) for t in opt.graph.initializer}
    output_name = opt.graph.output[0].name

    # (нормировки в веса свёрток не вносятся: в этой модели между ними стоит ReLU)
    consts = {k: numpy_helper.from_array(np.asarray(v), k) for k, v in init.items() if k != 'feature_lens'}

    # веса свёрток — int8 с масштабом на выходной канал (21 млн параметров: во float16 это 42 МБ,
    # для колонки много); проверяем, что векторы голоса при этом не меняются
    q = {}
    for n in nodes:
        if n.op_type == 'Conv' and n.input[1] in init:
            w = init[n.input[1]].astype(np.float64)
            sc = np.abs(w).reshape(w.shape[0], -1).max(1) / 127.0
            sc[sc == 0] = 1.0
            wq = np.clip(np.round(w / sc[:, None, None]), -127, 127).astype(np.int8)
            q[n.input[1]] = (wq, sc.astype(np.float32))
            init[n.input[1]] = (wq.astype(np.float64) * sc[:, None, None]).astype(np.float32)
    consts = {k: numpy_helper.from_array(np.asarray(v), k) for k, v in init.items() if k != 'feature_lens'}
    kinds = sorted({n.op_type for n in nodes})
    assert all(k in OPS for k in kinds), f'неизвестные операции: {[k for k in kinds if k not in OPS]}'
    print('  операций:', {k: sum(1 for n in nodes if n.op_type == k) for k in kinds})
    consts = {k: (v if isinstance(v, onnx.TensorProto) else numpy_helper.from_array(np.asarray(v), k))
              for k, v in init.items()
              if k != 'feature_lens'}
    init = {k: (numpy_helper.to_array(v) if isinstance(v, onnx.TensorProto) else np.asarray(v)) for k, v in consts.items()}

    # 3. формы и эталонные значения всех промежуточных тензоров
    outs = [helper.make_tensor_value_info(o, TensorProto.FLOAT, None) for n in nodes for o in n.output]
    g3 = helper.make_graph(nodes, 'g', [feat_in], outs + [opt.graph.output[0]], list(consts.values()))
    m3 = helper.make_model(g3, opset_imports=list(m.opset_import)); m3.ir_version = 8
    so2 = ort.SessionOptions(); so2.log_severity_level = 3; so2.graph_optimization_level = ort.GraphOptimizationLevel.ORT_DISABLE_ALL
    s3 = ort.InferenceSession(m3.SerializeToString(), so2, providers=['CPUExecutionProvider'])
    names = [o.name for o in s3.get_outputs()]
    x = np.random.RandomState(0).randn(1, FRAMES, 80).astype(np.float32)
    vals = s3.run(None, {'features': x})
    shapes = {nm: list(v.shape) for nm, v in zip(names, vals)}
    final = vals[-1]
    rng = np.random.RandomState(1)
    for trial in range(3):
        xx = rng.randn(1, FRAMES, 80).astype(np.float32) * 3
        a_ = s3.run(None, {'features': xx})[-1].ravel()
        b_ = ref_sess.run(None, {'features': xx, 'feature_lens': np.array([1.0], np.float32)})[0].ravel()
        print('  проверка int8-весов, проба %d: косинус с исходной моделью = %.6f' % (trial, float(a_ @ b_ / np.linalg.norm(a_) / np.linalg.norm(b_))))
    print('  совпадение с исходной моделью: max|diff| = %.2e' % float(np.abs(final - ref).max()))

    # 4. файл
    tensors, tid = [], {}
    def add(name, arr=None):
        if name not in tid:
            tid[name] = len(tensors); tensors.append((name, arr))
        return tid[name]
    for n in nodes:
        for o in n.output:
            add(o)
    for nm in ('features', output_name):
        add(nm)
    for name in consts:
        add(name, init[name])
    code = {k: i for i, k in enumerate(OPS)}
    body = b''
    def ints_of(name):
        return [int(v) for v in np.asarray(init[name]).ravel().tolist()]
    for n in nodes:
        a, k, ins, ii, ff = attrs(n), n.op_type, [], [], []
        if k == 'Conv':
            ins = [n.input[1]] + ([n.input[2]] if len(n.input) > 2 and n.input[2] else [])
            pads = iattr(a, 'pads', [0, 0])
            ii = iattr(a, 'group', 1)[:1] + iattr(a, 'dilations', [1])[-1:] + iattr(a, 'strides', [1])[-1:] \
                 + pads[:1] + pads[-1:] if len(pads) == 2 else \
                 iattr(a, 'group', 1)[:1] + iattr(a, 'dilations', [1])[-1:] + iattr(a, 'strides', [1])[-1:] + pads[2:4]
        elif k == 'BatchNormalization':
            ins = list(n.input[1:5]); ff = [float(a.get('epsilon', 1e-5))]
        elif k == 'Slice':
            st, en = ints_of(n.input[1]), ints_of(n.input[2])
            ax = ints_of(n.input[3]) if len(n.input) > 3 and n.input[3] else list(range(len(st)))
            sp = ints_of(n.input[4]) if len(n.input) > 4 and n.input[4] else [1] * len(st)
            ii = [len(st)] + [v for t in zip(st, en, ax, sp) for v in t]
        elif k == 'Pad':
            mode = a.get('mode', b'constant')
            mode = mode.decode() if isinstance(mode, bytes) else str(mode)
            ii = [{'constant': 0, 'reflect': 1, 'edge': 2, 'wrap': 3}[mode]] + ints_of(n.input[1])
            ff = [float(np.asarray(init[n.input[2]]).ravel()[0])] if len(n.input) > 2 and n.input[2] else [0.0]
        elif k in ('Unsqueeze', 'Squeeze'):
            ii = ints_of(n.input[1]) if len(n.input) > 1 and n.input[1] else iattr(a, 'axes', [])
        elif k == 'ReduceSum':
            ii = iattr(a, 'keepdims', 1) + (ints_of(n.input[1]) if len(n.input) > 1 and n.input[1] else iattr(a, 'axes', []))
        elif k == 'Tile':
            ii = ints_of(n.input[1])
        elif k == 'Clip':
            ff = [float(np.asarray(init[n.input[1]]).ravel()[0]) if len(n.input) > 1 and n.input[1] else -np.inf,
                  float(np.asarray(init[n.input[2]]).ravel()[0]) if len(n.input) > 2 and n.input[2] else np.inf]
        elif k == 'Transpose':
            ii = iattr(a, 'perm', [])
        elif k == 'Concat':
            ins = list(n.input[1:]); ii = iattr(a, 'axis', 0)
        elif k == 'Softmax':
            ii = iattr(a, 'axis', -1)
        elif k in ('Add', 'Mul', 'Sub', 'Div', 'Pow'):
            ins = [n.input[1]]		# второй операнд — тоже тензор (константа или промежуточный)
        elif k == 'Where':
            ins = list(n.input[1:3])	# Where(cond, X, Y): вход 0 — условие (константа), дальше X и Y
        ids = [tid[n.input[0]]] + [tid[i] for i in ins]
        body += struct.pack('<BB', code[k], len(ids)) + struct.pack('<%dI' % len(ids), *ids)
        body += struct.pack('<B', len(ii)) + (struct.pack('<%dq' % len(ii), *ii) if ii else b'')
        body += struct.pack('<B', len(ff)) + (struct.pack('<%df' % len(ff), *ff) if ff else b'')
        body += struct.pack('<I', tid[n.output[0]])
    tb = b''
    for name, arr in tensors:
        if arr is None:
            shp = [1, FRAMES, 80] if name == 'features' else shapes[name]
            tb += struct.pack('<Bi', 1, len(shp)) + struct.pack('<%di' % len(shp), *shp)
        elif name in q:
            wq, sc = q[name]
            tb += struct.pack('<Bi', 5, wq.ndim) + struct.pack('<%di' % wq.ndim, *wq.shape) + sc.astype(np.float32).tobytes() + wq.tobytes()
        elif arr.dtype == np.float32:
            tb += struct.pack('<Bi', 2, arr.ndim) + struct.pack('<%di' % arr.ndim, *arr.shape) + arr.astype(np.float32).tobytes()
        elif arr.dtype in (np.int64, np.int32):
            tb += struct.pack('<Bi', 3, arr.ndim) + struct.pack('<%di' % arr.ndim, *arr.shape) + arr.astype(np.int64).tobytes()
        elif arr.dtype == np.bool_:
            tb += struct.pack('<Bi', 4, arr.ndim) + struct.pack('<%di' % arr.ndim, *arr.shape) + arr.astype(np.uint8).tobytes()
        else:
            raise SystemExit(f'неподдерживаемый тип {arr.dtype} у {name}')
    last_use = {}
    for idx, n in enumerate(nodes):
        for i in n.input:
            if i:
                last_use[i] = idx
    free, live, peak = [], {}, 0
    for idx, n in enumerate(nodes):
        need = int(np.prod(shapes[n.output[0]]))
        fit = [b for b in free if b[0] >= need]
        if fit:
            buf = min(fit, key=lambda b: b[0]); free.remove(buf)
        else:
            buf = (need, None)
        live[n.output[0]] = buf; peak = max(peak, sum(b[0] for b in live.values()) + sum(b[0] for b in free))
        for i in n.input:
            if i and last_use.get(i) == idx and i in live:
                free.append(live.pop(i))
    print('  пик памяти под промежуточные тензоры при переиспользовании: %.1f МБ' % (peak * 4 / 1e6))
    path = os.path.join(out_dir, 'ecapa.bin')
    with open(path, 'wb') as f:
        f.write(b'ECAP' + struct.pack('<III', 1, len(nodes), len(tensors)) + body + tb)
    np.savez(os.path.join(out_dir, 'golden.npz'), x=x, emb=final, names=np.array(names), **{'v%03d' % i: v for i, v in enumerate(vals)})
    # эталонные значения всех промежуточных тензоров в порядке файла — для пошаговой проверки C
    by_name = dict(zip(names, vals))
    with open(os.path.join(out_dir, 'golden_tensors.bin'), 'wb') as f:
        for name, arr in tensors:
            if arr is None:
                v = (x if name == 'features' else by_name[name]).astype(np.float32)
                f.write(struct.pack('<i', v.size)); f.write(v.tobytes())
    json.dump({'shapes': shapes, 'ops': kinds, 'nodes': len(nodes), 'tensors': len(tensors)},
              open(os.path.join(out_dir, 'golden_shapes.json'), 'w'), indent=1)
    os.remove(opt_path)
    print(f'  записано: {len(nodes)} узлов, {len(tensors)} тензоров; файл {os.path.getsize(path) / 1e6:.1f} МБ')
    print('  сумма промежуточных тензоров без переиспользования: %.1f МБ' % (sum(int(np.prod(s)) for s in shapes.values()) * 4 / 1e6))


if __name__ == '__main__':
    main()
