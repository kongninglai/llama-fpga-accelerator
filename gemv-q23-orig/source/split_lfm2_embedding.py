#!/usr/bin/env python3
"""Give an LFM2 checkpoint a separate Q2_K or Q3_K output projection."""

import argparse
from dataclasses import dataclass, replace
import hashlib
import math
from pathlib import Path
import struct


METADATA_WIDTH = {0: 1, 1: 1, 2: 2, 3: 2, 4: 4, 5: 4, 6: 4, 7: 1, 10: 8, 11: 8, 12: 8}
TENSOR_FORMAT = {
    0: (1, 4), 1: (1, 2), 8: (32, 34), 10: (256, 84), 11: (256, 110),
    12: (256, 144), 13: (256, 176), 14: (256, 210), 30: (1, 2),
}
COMPAT_KEYS = {"general.architecture", "tokenizer.ggml.tokens", "tokenizer.ggml.merges"}
EMBEDDING = "token_embd.weight"
OUTPUT = "output.weight"
COPY_BLOCK = 4 * 1024 * 1024


def read_struct(stream, fmt):
    fmt = "<" + fmt
    return struct.unpack(fmt, stream.read(struct.calcsize(fmt)))


def read_string(stream):
    (size,) = read_struct(stream, "Q")
    return stream.read(size).decode("utf-8")


def skip_value(stream, kind):
    if kind == 8:
        (size,) = read_struct(stream, "Q")
        stream.seek(size, 1)
    elif kind == 9:
        item_kind, count = read_struct(stream, "IQ")
        if item_kind in METADATA_WIDTH:
            stream.seek(count * METADATA_WIDTH[item_kind], 1)
        else:
            for _ in range(count):
                skip_value(stream, item_kind)
    else:
        stream.seek(METADATA_WIDTH[kind], 1)


def aligned(size, alignment):
    return (size + alignment - 1) // alignment * alignment


@dataclass
class Tensor:
    name: str
    dimensions: tuple
    kind: int
    offset: int

    @property
    def size(self):
        block, size = TENSOR_FORMAT[self.kind]
        if self.dimensions[0] % block:
            raise ValueError(f"unaligned tensor width: {self.name}")
        return math.prod(self.dimensions) // block * size

    def write_info(self, stream, offset):
        name = self.name.encode("utf-8")
        stream.write(struct.pack("<Q", len(name)))
        stream.write(name)
        stream.write(struct.pack("<I" + "Q" * len(self.dimensions) + "IQ",
                                 len(self.dimensions), *self.dimensions, self.kind, offset))


class Model:
    def __init__(self, stream):
        magic, version, count, self.metadata_count = read_struct(stream, "4sIQQ")
        if magic != b"GGUF" or version != 3:
            raise ValueError("expected a GGUF v3 model")
        meta_start = stream.tell()
        self.alignment = 32
        self.compat = {}
        self.architecture = None
        for _ in range(self.metadata_count):
            key = read_string(stream)
            (kind,) = read_struct(stream, "I")
            start = stream.tell()
            if key == "general.architecture" and kind == 8:
                self.architecture = read_string(stream)
                stream.seek(start)
            if key == "general.alignment" and kind == 4:
                (self.alignment,) = read_struct(stream, "I")
            else:
                skip_value(stream, kind)
            end = stream.tell()
            if key in COMPAT_KEYS:
                stream.seek(start)
                self.compat[key] = (kind, hashlib.sha256(stream.read(end - start)).digest())
        meta_end = stream.tell()
        if self.alignment <= 0 or self.alignment & (self.alignment - 1):
            raise ValueError("invalid GGUF alignment")
        self.tensors = {}
        for _ in range(count):
            name = read_string(stream)
            (rank,) = read_struct(stream, "I")
            if not 1 <= rank <= 4 or name in self.tensors:
                raise ValueError(f"invalid GGUF tensor: {name}")
            dims = read_struct(stream, "Q" * rank)
            kind, offset = read_struct(stream, "IQ")
            self.tensors[name] = Tensor(name, dims, kind, offset)
        self.data_start = aligned(stream.tell(), self.alignment)
        stream.seek(meta_start)
        self.metadata = stream.read(meta_end - meta_start)
        self.stream = stream

    def copy_tensor(self, tensor, target):
        self.stream.seek(self.data_start + tensor.offset)
        remaining = tensor.size
        while remaining:
            block = self.stream.read(min(remaining, COPY_BLOCK))
            if not block:
                raise ValueError(f"truncated GGUF tensor: {tensor.name}")
            target.write(block)
            remaining -= len(block)


def write_model(base, donor, output_path, keep_donor_body=False):
    source = base.tensors.get(EMBEDDING)
    embedding = donor.tensors.get(EMBEDDING)
    if base.architecture != "lfm2" or donor.architecture != "lfm2":
        raise ValueError("both models must use the LFM2 architecture")
    if base.compat != donor.compat or "tokenizer.ggml.tokens" not in base.compat:
        raise ValueError("the two checkpoints must have the same tokenizer")
    if OUTPUT in base.tensors or OUTPUT in donor.tensors or source is None or source.kind not in (10, 11):
        raise ValueError("the projection source must use a tied Q2_K or Q3_K embedding")
    if embedding is None or embedding.dimensions != source.dimensions:
        raise ValueError("the donor must contain the matching input embedding")

    if keep_donor_body:
        base_shapes = {name: tensor.dimensions for name, tensor in base.tensors.items()}
        donor_shapes = {name: tensor.dimensions for name, tensor in donor.tensors.items()}
        if len(base_shapes) != 1 and base_shapes != donor_shapes:
            raise ValueError("the donor must have the same layer tensors and shapes")
        # Keep the donor's quantization metadata as well as its body weights.
        plan = [(donor, tensor) for tensor in donor.tensors.values()]
        metadata_model = donor
    else:
        if embedding.kind not in (1, 30):
            raise ValueError("the donor input embedding must be F16 or BF16")
        plan = [(donor, embedding) if tensor.name == EMBEDDING else (base, tensor)
                for tensor in base.tensors.values()]
        metadata_model = base
    plan.append((base, replace(source, name=OUTPUT)))
    write_tensors(plan, metadata_model, output_path)


def write_tensors(plan, metadata_model, output_path):
    alignment = metadata_model.alignment
    offsets = []
    offset = 0
    for _, tensor in plan:
        offsets.append(offset)
        offset = aligned(offset + tensor.size, alignment)

    with output_path.open("xb") as target:
        target.write(struct.pack("<4sIQQ", b"GGUF", 3, len(plan), metadata_model.metadata_count))
        target.write(metadata_model.metadata)
        for (_, tensor), data_offset in zip(plan, offsets):
            tensor.write_info(target, data_offset)
        target.write(b"\0" * (aligned(target.tell(), alignment) - target.tell()))
        for model, tensor in plan:
            model.copy_tensor(tensor, target)
            padding = aligned(tensor.size, alignment) - tensor.size
            target.write(b"\0" * padding)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("projection_source", type=Path)
    parser.add_argument("donor", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--keep-donor-body", action="store_true",
                        help="Keep all donor weights and add the quantized projection.")
    args = parser.parse_args()
    temporary = args.output.with_name(args.output.name + ".part")
    if args.output.exists() or temporary.exists():
        parser.error("output or temporary file already exists")
    try:
        with args.projection_source.open("rb") as base, args.donor.open("rb") as donor:
            write_model(Model(base), Model(donor), temporary, args.keep_donor_body)
        temporary.rename(args.output)
    finally:
        temporary.unlink(missing_ok=True)
    print(args.output)


if __name__ == "__main__":
    main()
