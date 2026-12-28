#!/usr/bin/env python3
"""Runs the assembly kernels in src/arch in a small interpreter and checks their output.

The instructions follow the ESP32-S3 Technical Reference Manual (chapter 1) and the ESP32-P4 one
(chapter 4), which documents the ESP32-S31's instructions. Registers and memory a kernel has not
set hold random values, so depending on one shows up as a wrong result.

SPDX-License-Identifier: MIT
"""
from pathlib import Path
import random
import re

ARCH = Path(__file__).resolve().parents[1] / "src/arch"
KERNELS = {"squid_simd_render_transitions", "squid_simd_build_transitions"}
WORD_MASK = 0xFFFFFFFF


class Chip:
    """How the two instruction sets differ."""

    def __init__(self, folder, prefix, first_argument, address_registers):
        self.folder = folder
        self.prefix = prefix
        self.first_argument = first_argument
        self.address_registers = address_registers


CHIPS = [
    Chip("esp32s3", "ee.", 2, {f"a{index}" for index in range(2, 16)}),
    # x8..x15 and x24..x31 only.
    Chip("esp32s31", "esp.", 0, {f"a{index}" for index in range(6)} |
         {"s0", "s1", "s8", "s9", "s10", "s11", "t3", "t4", "t5", "t6"}),
]


def load_functions(chip):
    """Every function of the chip's files as a list of [operation, operands...], macros expanded."""
    functions, macros = {}, {}
    for path in sorted((ARCH / chip.folder).glob("*.S")):
        body = macro = None
        source = re.sub(r"/\*.*?\*/", "", path.read_text(), flags=re.S)
        for line in source.splitlines():
            words = line.split("//")[0].replace(",", " ").split()
            if not words or words[0].startswith("#"):
                continue
            if words[0] == ".macro":
                macro = macros[words[1]] = (words[2:], [])
            elif words[0] == ".endm":
                macro = None
            elif macro:
                macro[1].append(words)
            elif re.fullmatch(r"squid_\w+:", words[0]):
                body = functions[words[0][:-1]] = []
            elif words[0] in macros:
                names, lines = macros[words[0]]
                values = {"\\" + name: value for name, value in zip(names, words[1:])}
                body.extend([values.get(word, word) for word in expanded] for expanded in lines)
            elif body is not None and (not words[0].startswith(".") or words[0].endswith(":")):
                body.append(words)
    return functions


def to_words(register):
    return [int.from_bytes(bytes(register[start:start + 4]), "little") for start in range(0, 16, 4)]


def from_words(words):
    return [byte for word in words for byte in word.to_bytes(4, "little")]


class Machine:
    def __init__(self, chip):
        self.chip = chip
        self.memory = {}
        self.stored = set()

    def write(self, address, data):
        self.memory.update((address + index, value) for index, value in enumerate(data))

    def load(self, address, count):
        assert address % count == 0, "misaligned load"
        assert all(address + index in self.memory for index in range(count)), "load outside the input"
        return [self.memory[address + index] for index in range(count)]

    def store(self, address, data):
        assert address % len(data) == 0, "misaligned store"
        self.write(address, data)
        self.stored.update(range(address, address + len(data)))

    def run(self, code, *arguments):
        vector = [[random.randrange(256) for _ in range(16)] for _ in range(8)]
        scalar = {f"a{self.chip.first_argument + index}": value for index, value in enumerate(arguments)}
        self.shift = None
        loop = None  # [first instruction, end label, passes left]
        position = 0
        while True:
            operation, *operands = code[position]
            position += 1
            if operation.endswith(":"):
                if loop and operation == loop[1] + ":":
                    loop[2] -= 1
                    if loop[2]:
                        position = loop[0]
            elif operation in ("ret", "retw.n"):
                return
            elif operation == "entry":
                pass
            elif operation == "li":
                scalar[operands[0]] = int(operands[1])
            elif operation in ("addi", "addmi"):
                scalar[operands[0]] = scalar[operands[1]] + int(operands[2])
            elif operation == "loopnez":
                assert scalar[operands[0]] > 0, "the kernels need at least one block"
                loop = [position, operands[1], scalar[operands[0]]]
            elif operation == "bnez":
                if scalar[operands[0]]:
                    label = operands[1].removesuffix("b") + ":"
                    position = max(index for index in range(position) if code[index][0] == label)
            elif operation == "ssai":
                self.shift = int(operands[0])
            else:
                assert operation.startswith(self.chip.prefix), operation
                self.run_vector(operation.removeprefix(self.chip.prefix), operands, vector, scalar)

    def run_vector(self, operation, operands, vector, scalar):
        assert all(name in self.chip.address_registers for name in operands
                   if name[0] in "ast"), f"{operation}: register not allowed"
        q = [int(name[1]) if re.fullmatch("q[0-7]", name) else None for name in operands]
        if operation == "vld.128.ip":
            vector[q[0]] = self.load(scalar[operands[1]], 16)
            scalar[operands[1]] += int(operands[2])
        elif operation == "vldbc.32.ip":
            vector[q[0]] = self.load(scalar[operands[1]], 4) * 4
            scalar[operands[1]] += int(operands[2])
        elif operation == "ldxq.32":
            lane, index_lane = int(operands[3]), int(operands[4])
            index = int.from_bytes(bytes(vector[q[1]][2 * index_lane:2 * index_lane + 2]), "little")
            entry = self.load(scalar[operands[2]] + 4 * index, 4)
            vector[q[0]] = vector[q[0]][:4 * lane] + entry + vector[q[0]][4 * lane + 4:]
        elif operation == "vst.128.ip":
            self.store(scalar[operands[1]], vector[q[0]])
            scalar[operands[1]] += int(operands[2])
        elif operation == "vst.l.64.ip":
            self.store(scalar[operands[1]], vector[q[0]][:8])
            scalar[operands[1]] += int(operands[2])
        elif operation == "zero.q":
            vector[q[0]] = [0] * 16
        elif operation == "andq":
            vector[q[0]] = [first & second for first, second in zip(vector[q[1]], vector[q[2]])]
        elif operation == "orq":
            vector[q[0]] = [first | second for first, second in zip(vector[q[1]], vector[q[2]])]
        elif operation == "movx.w.sar":
            self.shift = scalar[operands[0]]
        elif operation == "vsl.32":  # S3: bits shifted out are lost
            vector[q[0]] = from_words([word << self.shift & WORD_MASK for word in to_words(vector[q[1]])])
        elif operation == "vsl.u32":  # S31: saturates
            vector[q[0]] = from_words([min(word << self.shift, WORD_MASK) for word in to_words(vector[q[1]])])
        elif operation == "vsr.32":  # S3: copies of the sign bit come in
            vector[q[0]] = from_words([(word - (word >> 31 << 32)) >> self.shift & WORD_MASK
                                       for word in to_words(vector[q[1]])])
        elif operation == "vsr.u32":  # S31: zeros come in
            vector[q[0]] = from_words([word >> self.shift for word in to_words(vector[q[1]])])
        elif operation in ("vzip.8", "vunzip.8"):
            first, second = vector[q[0]], vector[q[1]]
            if operation == "vzip.8":
                both = [byte for pair in zip(first, second) for byte in pair]
            else:
                both = (first + second)[::2] + (first + second)[1::2]
            vector[q[0]], vector[q[1]] = both[:16], both[16:]
        else:
            raise NotImplementedError(operation)


FIRST_INPUT, SECOND_INPUT, OUTPUT, TABLES = 0x10000, 0x20010, 0x30000, 0x40000


def check(machine, kernel, code, arguments, output, expected):
    machine.run(code, *arguments)
    written = [machine.memory.get(output + index) for index in range(len(expected))]
    assert written == expected, f"{machine.chip.folder}: {kernel}"
    assert machine.stored == set(range(output, output + len(expected))), f"{kernel}: stored elsewhere"


def random_bytes(count):
    """Random bytes, or in one of four runs only 0x00 and 0xFF."""
    choices = (0x00, 0xFF) if random.randrange(4) == 0 else range(256)
    return [random.choice(choices) for _ in range(count)]


def main():
    random.seed(31)
    for chip in CHIPS:
        functions = load_functions(chip)
        assert set(functions) == KERNELS, f"{chip.folder}: {sorted(functions)}"
        for _ in range(200):
            block_count = random.randrange(1, 5)

            transitions = random_bytes(32 * block_count)
            tables = [[random.randrange(4) << 2 * position for _ in range(256)] for position in range(4)]
            machine = Machine(chip)
            machine.write(FIRST_INPUT, transitions)
            machine.write(TABLES, from_words([entry for table in tables for entry in table]))
            expected = [sum(tables[position][transitions[start + position]] for position in range(4))
                        for start in range(0, len(transitions), 4)]
            # The drive row only has to be 8-byte aligned.
            output = OUTPUT + 8 * random.randrange(2)
            check(machine, "squid_simd_render_transitions", functions["squid_simd_render_transitions"],
                  (TABLES, FIRST_INPUT, output, block_count), output, expected)

            target, glass = random_bytes(16 * block_count), random_bytes(16 * block_count)
            machine = Machine(chip)
            machine.write(FIRST_INPUT, target)
            machine.write(SECOND_INPUT, glass)
            machine.write(TABLES, from_words([0x0F0F0F0F, 0xF0F0F0F0]))
            expected = [byte for target_byte, glass_byte in zip(target, glass)
                        for byte in ((target_byte & 15) << 4 | glass_byte & 15,
                                     target_byte & 0xF0 | glass_byte >> 4)]
            check(machine, "squid_simd_build_transitions", functions["squid_simd_build_transitions"],
                  (FIRST_INPUT, SECOND_INPUT, OUTPUT, block_count, TABLES), OUTPUT, expected)
        print(f"{chip.folder}: kernels ok")


if __name__ == "__main__":
    main()
