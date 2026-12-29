"""What the fuzzers of this directory share: their options and the range of seeds."""
import argparse


def fuzz_options(doc, seeds="1..20", program="--vamsc"):
    """An argument parser with what every fuzzer takes; `doc` is the script's own documentation."""
    parser = argparse.ArgumentParser(description=doc, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument(program, required=True)
    parser.add_argument("--seeds", type=seed_range, default=seeds, help="A..B, or one seed (default: %(default)s)")
    parser.add_argument("--keep", metavar="DIR", help="leave the sources of failures there")
    return parser


def seed_range(text):
    first, _, last = text.partition("..")
    return range(int(first), int(last or first) + 1)
