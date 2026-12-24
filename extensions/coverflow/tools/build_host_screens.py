"""Compile the resident-owned NanoApps and Cover Flow page resources together."""
from pathlib import Path
import subprocess
import sys
import tempfile

import yaml


def fields(mapping):
    return {key.value: value for key, value in mapping.value}


def compile_screens(compiler, sources, output):
    sections = {}
    for directory in sources:
        for tag in yaml.safe_load((directory / "metadata.yaml").read_text()):
            section = yaml.compose((directory / f"{tag}.yaml").read_text())
            content = fields(section)
            if content["magic"].value != tag:
                raise ValueError(f"{directory}: expected {tag} section")
            if tag not in sections:
                sections[tag] = section
            else:
                fields(sections[tag])["resources"].value.extend(content["resources"].value)

    with tempfile.TemporaryDirectory(dir=output.parent) as temp:
        staging = Path(temp)
        (staging / "metadata.yaml").write_text(yaml.safe_dump(list(sections)))
        for tag, section in sections.items():
            content = fields(section)
            records = content["resources"].value
            records.sort(key=lambda record: int(fields(record)["id"].value, 0))
            ids = [int(fields(record)["id"].value, 0) for record in records]
            if len(set(ids)) != len(ids):
                raise ValueError(f"duplicate resource ID in {tag}")
            # These two page templates occupy disjoint numeric ranges.
            if any(b != a + 1 for a, b in zip(ids, ids[1:])):
                content["is_sequential"].value = "0"
            (staging / f"{tag}.yaml").write_text(yaml.serialize(section))
        compiled = staging / "screens.bin"
        subprocess.run([compiler, "create", staging, compiled], check=True)
        compiled.replace(output)


if __name__ == "__main__":
    compile_screens(sys.argv[1], [Path(p) for p in sys.argv[3:]], Path(sys.argv[2]))
