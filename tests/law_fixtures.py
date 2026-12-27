"""B15 expected instance operations, equations and source requests."""

from pathlib import Path

HERE = Path(__file__).resolve().parent
FIXTURES = HERE / "variants"
OPS = ("type", "pure", "bind", "map", "ap")
LAWS = {
    "LawfulFunctor": ("map_identity", "map_composition"),
    "LawfulApplicative": ("ap_identity", "ap_composition", "homomorphism", "interchange",
                          "map_consistency"),
    "LawfulMonad": ("left_identity", "right_identity", "associativity", "derived_map", "derived_ap"),
}


def instance(name):
    source = (FIXTURES / f"bind_{name}.ebi").read_text()
    return source.replace("-export_type", f"-lawful(monad, [{name}/1]).\n-export_type")
