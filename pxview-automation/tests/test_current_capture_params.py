from unittest.mock import Mock
import pytest
from pxview_automation import McpClient, PXView, ConfigError

def test_timed_capture_maps_to_single():
    c = McpClient()
    c._call_tool = Mock()
    c.start_capture(capture_configuration={"timedCaptureMode": {"durationSeconds": 1}})
    assert c._call_tool.call_args.args[1] == {"captureMode": "single", "durationSeconds": 1}

def test_stream_maps_to_channel_mode():
    c = McpClient()
    c._call_tool = Mock()
    c.start_capture(capture_configuration={"streamCaptureMode": {}})
    assert c._call_tool.call_args.args[1] == {"channelMode": "Stream", "captureMode": "single"}

def test_old_trigger_rejected():
    c = McpClient()
    c._call_tool = Mock()
    with pytest.raises(ConfigError):
        c.start_capture(capture_configuration={"digitalCaptureMode": {}})
    c._call_tool.assert_not_called()

def test_highlevel_instant_forwarded():
    pxv = PXView()
    pxv._client = Mock()
    pxv.capture(None, instant=True, wait=False)
    assert pxv._client.start_capture.call_args.kwargs["instant"] is True

def test_configure_cursors():
    c = McpClient()
    c._call_tool = Mock()
    c.configure_cursors("add", sample_pos=100)
    assert c._call_tool.call_args.args[1] == {"action": "add", "samplePos": 100}
