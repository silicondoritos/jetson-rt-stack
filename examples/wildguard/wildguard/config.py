"""Site configuration: cameras, zones, lines, class mapping and rules.

A site is a TOML (or JSON) file; see site.example.toml. Coordinates are
normalized to the frame, [0,1] x [0,1], origin top-left, so a config does not
change with the camera resolution.
"""
from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path

try:  # Python 3.11+
    import tomllib as _toml
except ModuleNotFoundError:  # 3.10 (JetPack 6): pip install tomli
    try:
        import tomli as _toml  # type: ignore
    except ModuleNotFoundError:
        _toml = None

Point = tuple[float, float]

# COCO-80 names, for trackers that send class ids without a labels file (jrt-track without --labels).
COCO80 = ("person bicycle car motorcycle airplane bus train truck boat traffic_light fire_hydrant stop_sign "
          "parking_meter bench bird cat dog horse sheep cow elephant bear zebra giraffe backpack umbrella handbag "
          "tie suitcase frisbee skis snowboard sports_ball kite baseball_bat baseball_glove skateboard surfboard "
          "tennis_racket bottle wine_glass cup fork knife spoon bowl banana apple sandwich orange broccoli carrot "
          "hot_dog pizza donut cake chair couch potted_plant bed dining_table toilet tv laptop mouse remote keyboard "
          "cell_phone microwave oven toaster sink refrigerator book clock vase scissors teddy_bear hair_drier "
          "toothbrush").split()

# Tracker labels (COCO) to site classes. Anything unmapped keeps its own label.
DEFAULT_CLASSES = {
    "person": "person",
    "car": "vehicle", "truck": "vehicle", "bus": "vehicle", "motorcycle": "vehicle", "bicycle": "vehicle",
    "dog": "wildlife", "cat": "wildlife", "horse": "wildlife", "sheep": "wildlife", "cow": "wildlife",
    "elephant": "wildlife", "bear": "wildlife", "zebra": "wildlife", "giraffe": "wildlife", "bird": "wildlife",
}


@dataclass
class Zone:
    name: str
    polygon: list[Point]
    restricted: bool = False   # alert-class presence here is an alert
    perimeter: bool = False    # a boundary zone: "fence", "wire", "perimeter" questions match it
    tags: list[str] = field(default_factory=list)


@dataclass
class Line:
    name: str
    a: Point
    b: Point
    tags: list[str] = field(default_factory=list)
    alert: bool = True           # false: a counting line (crossings recorded, no alert)


@dataclass
class Camera:
    name: str
    objects: str = ""            # udp://HOST:PORT where this camera's jrt-track sends objects
    forward: str = ""            # udp://HOST:PORT to pass the same datagrams on to (jrt-push --objects, overlay)
    zones: list[Zone] = field(default_factory=list)
    lines: list[Line] = field(default_factory=list)
    night_alert: bool = True     # alert on any person/vehicle at night (off for a gate with legitimate traffic)


@dataclass
class Rules:
    min_visit_s: float = 1.0       # shorter visits are noise
    close_after_s: float = 2.0     # a visit ends this long after its object was last seen in the zone
    loiter_s: float = 60.0         # presence this long in one zone is loitering
    crawl_aspect: float = 1.3      # person box width/height above this: crawling or prone posture
    crawl_min_frac: float = 0.5    # ... in at least this fraction of the visit's frames
    night: tuple[str, str] = ("19:00", "06:00")
    alert_classes: list[str] = field(default_factory=lambda: ["person", "vehicle"])
    alert_cooldown_s: float = 120.0  # one radio alert per (camera, zone, class) per cooldown


@dataclass
class Site:
    name: str = "site"
    relay: str = ""                # jrt-relay base URL, for clip links and keyframes
    relay_token: str = ""          # jrt-relay --token, if set (keyframe grabs send it as the jrt_t cookie)
    db: str = "wildguard.db"
    classes: dict[str, str] = field(default_factory=lambda: dict(DEFAULT_CLASSES))
    rules: Rules = field(default_factory=Rules)
    cameras: list[Camera] = field(default_factory=list)
    models: dict = field(default_factory=dict)   # [models] section: endpoints, see site.example.toml
    lora: dict = field(default_factory=dict)     # [lora] section

    def camera(self, name: str) -> Camera | None:
        return next((c for c in self.cameras if c.name == name), None)

    def zone_names(self) -> list[str]:
        return sorted({z.name for c in self.cameras for z in c.zones})


def _points(v, what: str) -> list[Point]:
    pts = [(float(p[0]), float(p[1])) for p in v]
    for x, y in pts:
        if not (0.0 <= x <= 1.0 and 0.0 <= y <= 1.0):
            raise ValueError(f"{what}: point ({x}, {y}) is outside the normalized frame [0,1]")
    return pts


def from_dict(d: dict) -> Site:
    s = d.get("site", {})
    r = d.get("rules", {})
    unknown = set(r) - set(Rules.__dataclass_fields__)
    if unknown:
        raise ValueError(f"[rules]: unknown keys {sorted(unknown)}")
    rules = Rules(**{k: (tuple(v) if k == "night" else v) for k, v in r.items()})
    classes = dict(DEFAULT_CLASSES)
    classes.update(d.get("classes", {}))
    cams = []
    for c in d.get("camera", []):
        zones = []
        for z in c.get("zone", []):
            poly = _points(z["polygon"], f"zone {z['name']}")
            if len(poly) < 3:
                raise ValueError(f"zone {z['name']}: a polygon needs at least 3 points")
            zones.append(Zone(z["name"], poly, bool(z.get("restricted", False)), bool(z.get("perimeter", False)),
                              list(z.get("tags", []))))
        lines = []
        for ln in c.get("line", []):
            a, b = _points(ln["points"], f"line {ln['name']}")[:2]
            lines.append(Line(ln["name"], a, b, list(ln.get("tags", [])), bool(ln.get("alert", True))))
        cams.append(Camera(c["name"], c.get("objects", ""), c.get("forward", ""), zones, lines,
                           bool(c.get("night_alert", True))))
    names = [c.name for c in cams]
    if len(set(names)) != len(names):
        raise ValueError("camera names must be unique")
    return Site(name=s.get("name", "site"), relay=s.get("relay", "").rstrip("/"), relay_token=s.get("relay_token", ""),
                db=s.get("db", "wildguard.db"),
                classes=classes, rules=rules, cameras=cams, models=d.get("models", {}), lora=d.get("lora", {}))


def load(path: str | Path) -> Site:
    p = Path(path)
    text = p.read_text()
    if p.suffix == ".json":
        return from_dict(json.loads(text))
    if _toml is None:
        raise RuntimeError("TOML configs need Python 3.11+ or `pip install tomli` (or use a .json config)")
    return from_dict(_toml.loads(text))
