"""Generate authored node paths and slot counts from the formal model's flatc JSON export."""
import argparse
import json
from pathlib import Path


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("model", type=Path)
    p.add_argument("output", type=Path)
    a = p.parse_args()
    nodes = json.loads(a.model.read_text())["nodes"]
    paths = []
    targets = []
    for rank, node in enumerate(nodes):
        parent = node["parent"]
        if parent >= rank or parent < -1 or "/" in node["name"]:
            raise ValueError("Invalid model hierarchy")
        path = (paths[parent] + "/" if parent >= 0 else "") + node["name"]
        paths.append(path)
        if node.get("mesh_guid"):
            targets.append([path, len(node["material_guids"])])
    if len({p for p, _ in targets}) != 1296 or sum(n for _, n in targets) != 1591:
        raise ValueError("Production Bistro topology changed")
    a.output.write_text("export const targets: [string,number][] = " + json.dumps(targets) + ";\n")


if __name__ == "__main__":
    main()
