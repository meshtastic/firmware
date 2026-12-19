#!/usr/bin/env python3
# trunk-ignore-all(ruff/F821)
# trunk-ignore-all(flake8/F821): For SConstruct imports
import os
from pathlib import Path

Import("env")

constraints = Path(
    env.subst("$PROJECT_DIR/variants/esp32p4/idf-component-constraints.txt")
)
if not constraints.is_file():
    raise FileNotFoundError(f"ESP32-P4 component constraints not found: {constraints}")

os.environ["IDF_COMPONENT_CONSTRAINT_FILES"] = str(constraints)
env["ENV"]["IDF_COMPONENT_CONSTRAINT_FILES"] = str(constraints)
