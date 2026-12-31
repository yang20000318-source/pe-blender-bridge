import ast,tempfile,contextlib
from types import SimpleNamespace as NS
from pathlib import Path
from unittest.mock import Mock,patch
src=Path(__file__).resolve().parents[1]/'PE_Max_Bridge_2.0.0/pe_max_bridge.py'
tree=ast.parse(src.read_text('utf8'))
tree.body=[n for n in tree.body if isinstance(n,ast.FunctionDef) and n.name in ('_poll','_manual_packages','receive_from_pe','_claim_offer')]
exec(compile(tree,str(src),'exec'))
_TOOLBAR=True
_BUSY=False
_TIMER=Mock()
_PROMPTED=set()
_IMPORTED=set()
_confirm_offer=Mock(return_value=False)
QtWidgets=Mock()
QtWidgets.QMessageBox.Yes=True
_max_main_window=Mock()
_progress=lambda *a: contextlib.nullcontext(Mock())
_import=Mock(return_value=[1])
_operation_error=Mock(return_value='')
class _Cancelled(Exception): pass
def restart():
    _PROMPTED.clear()
    _IMPORTED.clear()
    _poll()
with tempfile.TemporaryDirectory() as d:
    INBOX=Path(d)
    for i in range(4):
        (INBOX/f'PEToMax_{i}.penb').touch()
        _poll()
    assert _confirm_offer.call_count==4
    restart()
    assert _confirm_offer.call_count==4 and len(_manual_packages())==4
    receive_from_pe()
    assert len(_manual_packages())==3
    _confirm_offer.return_value=True
    (INBOX/'PEToMax_new.penb').touch()
    _import.side_effect=_Cancelled()
    restart()
    restart()
    assert _confirm_offer.call_count==5 and len(_manual_packages())==4
    _import.side_effect=None
    (INBOX/'PEToMax_busy.penb').touch()
    with patch.object(Path,'unlink',side_effect=PermissionError()):
        _poll()
    restart()
    assert len(_manual_packages())==4 and _confirm_offer.call_count==6
    (INBOX/'PEToMax_final.penb').touch()
    _poll()
    restart()
    assert _confirm_offer.call_count==7 and not (INBOX/'PEToMax_final.penb').exists()
    print('PASS restart, manual, cancellation, locked file, new offer')
