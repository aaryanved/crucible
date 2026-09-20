"""Tests for the parts of the nuPlan converter that decide what a scenario
contains: geometry decoding, the box test that drops labelling artefacts,
and the rule that keeps parked cars from appearing out of nowhere.

    .venv/bin/python -m pytest pipelines/tests -q
"""

import math
import os
import struct
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "nuplan"))
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__)))),
                                "pipelines", "fbgen"))

from convert import boxes_overlap, extend_parked, gpkg_points, gpkg_polygon_ring  # noqa: E402


def gpkg(wkb: bytes) -> bytes:
    """Wrap WKB in a GeoPackage blob header with no envelope."""
    return b"GP" + bytes([0, 1]) + struct.pack("<i", 4326) + wkb


def polygon_wkb(ring, dims=2, gtype=3):
    body = struct.pack("<BI", 1, gtype) + struct.pack("<I", 1) + struct.pack("<I", len(ring))
    for p in ring:
        body += struct.pack("<" + "d" * dims, *p)
    return body


def test_polygon_ring_is_decoded_unclosed():
    ring = [(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0), (0.0, 0.0)]  # closed in the file
    out = gpkg_polygon_ring(gpkg(polygon_wkb(ring)))
    assert out == ring[:-1]


def test_polygon_ring_handles_z_coordinates():
    ring3 = [(0.0, 0.0, 5.0), (2.0, 0.0, 5.0), (2.0, 2.0, 5.0), (0.0, 0.0, 5.0)]
    out = gpkg_polygon_ring(gpkg(polygon_wkb(ring3, dims=3, gtype=1003)))
    assert out == [(0.0, 0.0), (2.0, 0.0), (2.0, 2.0)]


def test_linestring_is_decoded():
    pts = [(1.0, 2.0), (3.0, 4.0)]
    body = struct.pack("<BI", 1, 2) + struct.pack("<I", len(pts))
    for p in pts:
        body += struct.pack("<dd", *p)
    assert gpkg_points(gpkg(body)) == pts


def test_boxes_overlap_is_orientation_aware():
    ego = (0.0, 0.0, 0.0, 5.0, 2.0)  # 5 x 2 m, pointing along +x
    assert boxes_overlap(ego, (2.0, 0.0, 0.0, 5.0, 2.0))          # nose to nose, overlapping
    assert not boxes_overlap(ego, (5.5, 0.0, 0.0, 5.0, 2.0))      # just clear ahead
    assert not boxes_overlap(ego, (0.0, 2.5, 0.0, 5.0, 2.0))      # alongside, clear
    assert boxes_overlap(ego, (0.0, 2.0, math.pi / 2, 5.0, 2.0))  # crossing at right angles
    # A long box turned 45 degrees reaches a corner a square one would miss.
    assert boxes_overlap(ego, (3.6, 2.4, math.pi / 4, 5.0, 2.0))
    assert not boxes_overlap(ego, (3.6, 2.4, 0.0, 1.0, 1.0))


def state(x, y, vx=0.0, vy=0.0):
    return (x, y, 0.0, vx, vy)


def test_parked_track_is_extended_back_to_the_window_start():
    seq = [None, None, state(10.0, 3.0), state(10.0, 3.0)]
    out = extend_parked(seq)
    assert out[0] == (10.0, 3.0, 0.0, 0.0, 0.0)
    assert out[1] == out[0]
    assert out[2:] == seq[2:]


def test_a_track_that_moved_is_left_alone():
    seq = [None, state(10.0, 3.0, vx=4.0), state(14.0, 3.0, vx=4.0)]
    assert extend_parked(seq) == seq


def test_a_track_seen_from_the_start_is_left_alone():
    seq = [state(10.0, 3.0), None, state(10.0, 3.0)]
    assert extend_parked(seq) == seq


def test_a_track_is_not_extended_past_its_last_sighting():
    # A car observed stationary and then lost may have driven off; only the
    # gap before the first sighting is filled.
    seq = [None, state(10.0, 3.0), None]
    out = extend_parked(seq)
    assert out[0] == (10.0, 3.0, 0.0, 0.0, 0.0)
    assert out[2] is None
