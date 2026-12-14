"""Launch the same bridge instance from the script and from Ribbon actions."""
import sys
from pathlib import Path

folder = str(Path(__file__).resolve().parent)
if folder not in sys.path:
    sys.path.insert(0, folder)
import pe_max_bridge

pe_max_bridge.show()
