"""Material table format 1: parser, layering and matcher.

This is the reference the plugin's src/material_table.cpp mirrors line by line. The parity test
(tests/material_table/) runs both over the same sample and compares the output, so a change here
needs the same change there (and the expected files regenerated with match.py parity).

Rules of the reader (docs: MATERIAL-TABLE-PLAN.md 2.3-2.5):
- Bytes are read as Latin-1 so Python and C++ see the same characters; only ASCII A-Z are lowered.
- ';' or '#' starts a comment anywhere on a line. Blank lines are ignored. A UTF-8 BOM is skipped.
- The first content line must be 'format = N'. N above FORMAT: the file is "too new" (rejected).
- 'delete = <rule>' lines may follow before the first section.
- Sections: [class NAME], [rule NAME], [material KEY], [fallback].
- The first error stops the file; the whole file is rejected (file and line reported).
"""
import os, re, struct

FORMAT = 1

FLAG_NAMES = ('specflag', 'specmap', 'metal', 'envmap', 'dielectricenv', 'alphatest', 'alphablend', 'decal',
              'twosided', 'skinned', 'emissive', 'skin', 'hair', 'eye', 'effect', 'water', 'glass', 'terrain',
              'foliage')
FLAG_BIT = {n: 1 << i for i, n in enumerate(FLAG_NAMES)}
NUM_CONDS = ('smooth', 'speclevel', 'gloss.p10', 'gloss.p50')
PATTERN_FIELDS = ('tex', 'mat', 'mesh', 'shape', 'root', 'env', 'any')
CLASS_KEYS = ('coat', 'ramp', 'coat.noramp', 'coat.ior', 'coat.color', 'coat.darkening', 'fuzz', 'fuzz.color',
              'diffuse.roughness', 'specular', 'metal.tint', 'film')
FALLBACK_KEYS = ('gloss.coat', 'gloss.ramp', 'smooth.min', 'speclevel.min')
# Fallback classes (FALLBACK.md). fb-gloss and fb-ramp differ only in the label.
FALLBACK_RAMP_SMOOTH = 0.95
FALLBACK_FX_FLAGS = ('skin', 'decal', 'alphablend', 'effect', 'hair')

_LOWER = {c: c + 32 for c in range(ord('A'), ord('Z') + 1)}
_NUM_RE = re.compile(r'-?([0-9]+\.?[0-9]*|\.[0-9]+)$')
_INT_RE = re.compile(r'-?[0-9]+$')
_NAME_RE = re.compile(r'[a-z0-9][a-z0-9._-]*$')
_STABLE_RE = re.compile(r'mat_[0-9a-f]{16}$')
_COND_RE = re.compile(r'(smooth|speclevel|gloss\.p10|gloss\.p50)(>=|<)(.*)$')


def f32(x):
    """Round to float32, as the plugin stores every number."""
    return struct.unpack('<f', struct.pack('<f', x))[0]


def lower(s):
    return s.translate(_LOWER)


def normalize(s):
    """Lower case (ASCII), '/' -> '\\'. Used for patterns, material keys and the query's fields."""
    return lower(s).replace('/', '\\')


def split_ws(s):
    return [t for t in re.split(r'[ \t]+', s) if t]


def strip_ws(s):
    return s.strip(' \t')


class TableError(Exception):
    def __init__(self, line, msg):
        Exception.__init__(self, msg)
        self.line, self.msg = line, msg


def parse_number(tok, lo=None, hi=None, what='value'):
    if not _NUM_RE.fullmatch(tok):
        raise ValueError('bad number "%s" for %s' % (tok, what))
    v = f32(float(tok))
    if (lo is not None and v < f32(lo)) or (hi is not None and v > f32(hi)):
        raise ValueError('%s %s out of range [%g, %g]' % (what, tok, lo, hi))
    return v


# ----------------------------------------------------------------------------------------------- patterns

class Pattern:
    __slots__ = ('text', 'start', 'end', 'parts')

    def __init__(self, text):
        self.text = text
        p = text
        self.start = p.startswith('^')
        if self.start:
            p = p[1:]
        self.end = p.endswith('$')
        if self.end:
            p = p[:-1]
        self.parts = p.split('*')
        if not ''.join(self.parts) and not (self.start and self.end and len(self.parts) == 1):
            raise ValueError('pattern "%s" matches everything' % text)

    def match(self, s):
        parts = self.parts
        if len(parts) == 1:
            t = parts[0]
            if self.start and self.end:
                return s == t
            if self.start:
                return s.startswith(t)
            if self.end:
                return s.endswith(t)
            return t in s
        first, last = parts[0], parts[-1]
        if self.start:
            if not s.startswith(first):
                return False
            pos = len(first)
        else:
            i = s.find(first)
            if i < 0:
                return False
            pos = i + len(first)
        end = len(s)
        if self.end:
            if len(s) - pos < len(last) or not s.endswith(last):
                return False
            end = len(s) - len(last)
        for mid in parts[1:-1]:
            i = s.find(mid, pos)
            if i < 0 or i + len(mid) > end:
                return False
            pos = i + len(mid)
        if not self.end:
            return s.find(last, pos) >= 0
        return True


def parse_patterns(value):
    out = []
    for t in value.split('|'):
        t = strip_ws(t)
        if t:
            out.append(Pattern(normalize(t)))
    if not out:
        raise ValueError('empty pattern list')
    return out


# ----------------------------------------------------------------------------------------------- values

class Values:
    """A class's values. Unset optional fields are None (defaults: coat IOR 1.5, white, darkening 0)."""
    __slots__ = ('coat', 'ramp', 'noramp', 'coat_ior', 'coat_color', 'coat_darkening', 'fuzz', 'fuzz_color',
                 'fuzz_albedo', 'diffuse_roughness', 'specular', 'specular_ior', 'specular_color', 'metal_tint',
                 'film', 'film_ior')

    def __init__(self):
        for k in self.__slots__:
            setattr(self, k, None)
        # noramp: None = same as coat; 'none' = no coat without the ramp; (w, r) otherwise

    def empty(self):
        return all(getattr(self, k) is None for k in self.__slots__)

    def format(self):
        """Canonical text, identical to MaterialTable::FormatValues in the plugin."""
        o = []
        f = lambda *v: ','.join('%.3f' % x for x in v)
        if self.coat is not None:
            o.append('coat=' + f(*self.coat))
            if self.ramp is not None:
                o.append('ramp=' + f(*self.ramp))
            if self.noramp == 'none':
                o.append('noramp=none')
            elif self.noramp is not None:
                o.append('noramp=' + f(*self.noramp))
            if self.coat_ior is not None:
                o.append('coat.ior=' + f(self.coat_ior))
            if self.coat_color is not None:
                o.append('coat.color=' + f(*self.coat_color))
            o.append('coat.darkening=' + f(self.coat_darkening if self.coat_darkening is not None else 0.0))
        if self.fuzz is not None:
            o.append('fuzz=' + f(*self.fuzz))
            if self.fuzz_color is not None:
                o.append('fuzz.color=' + f(*self.fuzz_color))
            if self.fuzz_albedo is not None:
                o.append('fuzz.color=albedo:' + f(self.fuzz_albedo))
        if self.diffuse_roughness is not None:
            o.append('diffuse.roughness=' + f(self.diffuse_roughness))
        if self.specular is not None:
            o.append('specular=' + f(self.specular))
            if self.specular_ior is not None:
                o.append('specular.ior=' + f(self.specular_ior))
            if self.specular_color is not None:
                o.append('specular.color=' + f(*self.specular_color))
        if self.metal_tint is not None:
            o.append('metal.tint=' + f(*self.metal_tint))
        if self.film is not None:
            o.append('film=' + f(self.film))
            if self.film_ior is not None:
                o.append('film.ior=' + f(self.film_ior))
        return ' '.join(o) if o else '-'

    # convenience for the tools: (coat w, coat r, fuzz w, fuzz r, ramp) as a runtime with/without the ramp sees it
    def effective(self, ramp_on):
        cw = cr = fw = fr = 0.0
        ramp = None
        if self.coat is not None:
            if ramp_on:
                cw, cr = self.coat
                ramp = self.ramp
            elif self.noramp is None:
                cw, cr = self.coat
            elif self.noramp != 'none':
                cw, cr = self.noramp
        if self.fuzz is not None:
            fw, fr = self.fuzz
        return (cw, cr, fw, fr, ramp)


def _nums(tokens, n, lo, hi, key):
    if len(tokens) not in (n if isinstance(n, tuple) else (n,)):
        raise ValueError('%s takes %s numbers' % (key, ' or '.join(str(x) for x in (n if isinstance(n, tuple) else (n,)))))
    return [parse_number(t, lo, hi, key) for t in tokens]


def set_class_key(v, key, value):
    """Parse one class key into v. Raises ValueError. Returns False if the key is not a class key."""
    tok = split_ws(value)
    ltok = [lower(t) for t in tok]
    if key == 'coat':
        v.coat = tuple(_nums(tok, 2, 0, 1, key))
    elif key == 'ramp':
        lo, hi = _nums(tok, 2, 0, 1, key)
        if not lo < hi:
            raise ValueError('ramp needs lo < hi')
        v.ramp = (lo, hi)
    elif key == 'coat.noramp':
        v.noramp = 'none' if ltok == ['none'] else tuple(_nums(tok, 2, 0, 1, key))
    elif key == 'coat.ior':
        v.coat_ior = _nums(tok, 1, 1, 3, key)[0]
    elif key == 'coat.color':
        v.coat_color = tuple(_nums(tok, 3, 0, 1, key))
    elif key == 'coat.darkening':
        v.coat_darkening = _nums(tok, 1, 0, 1, key)[0]
    elif key == 'fuzz':
        v.fuzz = tuple(_nums(tok, 2, 0, 1, key))
    elif key == 'fuzz.color':
        if ltok and ltok[0] == 'albedo':
            v.fuzz_albedo = _nums(tok[1:], 1, 0, 1, 'fuzz.color albedo')[0]
        else:
            v.fuzz_color = tuple(_nums(tok, 3, 0, 1, key))
    elif key == 'diffuse.roughness':
        v.diffuse_roughness = _nums(tok, 1, 0, 1, key)[0]
    elif key == 'specular':
        if len(tok) not in (1, 2, 4, 5):
            raise ValueError('specular takes weight [ior] [r g b]')
        v.specular = parse_number(tok[0], 0, 1, 'specular weight')
        if len(tok) in (2, 5):
            v.specular_ior = parse_number(tok[1], 1, 3, 'specular ior')
        if len(tok) >= 4:
            v.specular_color = tuple(parse_number(t, 0, 1, 'specular color') for t in tok[-3:])
    elif key == 'metal.tint':
        v.metal_tint = tuple(_nums(tok, 3, 0, 1, key))
    elif key == 'film':
        x = _nums(tok, (1, 2), None, None, key)
        v.film = parse_number(tok[0], 0, 2000, 'film thickness')
        if len(x) == 2:
            v.film_ior = parse_number(tok[1], 1, 3, 'film ior')
    else:
        return False
    return True


def check_class(v, lines):
    """Section-end checks. lines: key -> line number."""
    if v.ramp is not None and v.coat is None:
        raise TableError(lines['ramp'], 'ramp without coat')
    if v.noramp is not None and v.ramp is None:
        raise TableError(lines['coat.noramp'], 'coat.noramp without ramp')
    for k in ('coat.ior', 'coat.color', 'coat.darkening'):
        if k in lines and v.coat is None:
            raise TableError(lines[k], '%s without coat' % k)
    if 'fuzz.color' in lines and v.fuzz is None:
        raise TableError(lines['fuzz.color'], 'fuzz.color without fuzz')


# ----------------------------------------------------------------------------------------------- sections

class ClassDef:
    def __init__(self, name, line):
        self.name, self.line, self.values, self.key_lines = name, line, Values(), {}


class RuleDef:
    def __init__(self, name, line):
        self.name, self.line = name, line
        self.cls = None
        self.class_line = 0
        self.inc = {}   # field -> [Pattern]
        self.exc = {}
        self.when = []  # (negate, kind, arg, op, x): kind 'flag' (arg = bit) or 'num' (arg = name)
        self.priority = 0
        self.has_priority = False
        self.file = ''


class MaterialDef:
    def __init__(self, key, line):
        self.key, self.line = key, line
        self.cls = None
        self.class_line = 0
        self.values = Values()
        self.key_lines = {}
        self.file = ''


class ParsedFile:
    def __init__(self, name):
        self.name = name
        self.format = 0
        self.too_new = False
        self.error = None     # (line, message)
        self.deletes = []     # (rule name, line)
        self.classes = {}
        self.class_order = []
        self.rules = []
        self.materials = {}
        self.fallback = {}    # key -> value
        self.fallback_line = 0


def parse_text(name, text):
    """Parse one file. Never raises for content errors: pf.error is set instead."""
    pf = ParsedFile(name)
    try:
        _parse(pf, text)
    except TableError as e:
        pf.error = (e.line, e.msg)
    return pf


def _parse(pf, text):
    if text.startswith('\xef\xbb\xbf'):
        text = text[3:]
    section = None       # ('class', ClassDef) etc.
    seen = {}            # (kind, name) -> line, duplicates in one file

    def close(sec):
        if sec is None:
            return
        kind, obj = sec
        if kind == 'class':
            if obj.name == 'none' and not obj.values.empty():
                raise TableError(obj.line, 'class none cannot have values')
            check_class(obj.values, obj.key_lines)
        elif kind == 'rule':
            if obj.cls is None:
                raise TableError(obj.line, 'rule %s has no class' % obj.name)
            if not obj.inc and not obj.when:
                raise TableError(obj.line, 'rule %s has no tex, mat, mesh, shape, any or when' % obj.name)
        elif kind == 'material':
            if obj.cls is None and obj.values.empty():
                raise TableError(obj.line, 'material %s needs a class or values' % obj.key)
            if obj.cls is not None and not obj.values.empty():
                raise TableError(obj.class_line, 'material %s has a class and values' % obj.key)
            check_class(obj.values, obj.key_lines)

    lineno = 0
    for raw in text.split('\n'):
        lineno += 1
        line = raw
        for c in ';#':
            i = line.find(c)
            if i >= 0:
                line = line[:i]
        line = line.strip(' \t\r')
        if not line:
            continue
        if line[0] == '[':
            if pf.format == 0:
                raise TableError(lineno, 'missing "format = %d" line before the first section' % FORMAT)
            if line[-1] != ']':
                raise TableError(lineno, 'section header without "]"')
            inner = strip_ws(line[1:-1])
            sp = re.search(r'[ \t]', inner)
            kind = lower(inner[:sp.start()] if sp else inner)
            sname = strip_ws(inner[sp.start():]) if sp else ''
            close(section)
            if kind in ('class', 'rule'):
                sname = lower(sname)
                if not _NAME_RE.fullmatch(sname):
                    raise TableError(lineno, 'bad %s name "%s"' % (kind, sname))
            elif kind == 'material':
                sname = normalize(sname)
                if not sname:
                    raise TableError(lineno, 'material section without a key')
            elif kind == 'fallback':
                if sname:
                    raise TableError(lineno, '[fallback] takes no name')
            else:
                raise TableError(lineno, 'unknown section [%s]' % kind)
            if (kind, sname) in seen:
                raise TableError(lineno, 'duplicate section [%s%s] (first at line %d)'
                                 % (kind, ' ' + sname if sname else '', seen[(kind, sname)]))
            seen[(kind, sname)] = lineno
            if kind == 'class':
                section = ('class', ClassDef(sname, lineno))
                pf.classes[sname] = section[1]
                pf.class_order.append(sname)
            elif kind == 'rule':
                section = ('rule', RuleDef(sname, lineno))
                section[1].file = pf.name
                pf.rules.append(section[1])
            elif kind == 'material':
                section = ('material', MaterialDef(sname, lineno))
                section[1].file = pf.name
                pf.materials[sname] = section[1]
            else:
                section = ('fallback', None)
                pf.fallback_line = lineno
            continue
        eq = line.find('=')
        if eq < 0:
            raise TableError(lineno, 'expected "key = value"')
        key = lower(strip_ws(line[:eq]))
        value = strip_ws(line[eq + 1:])
        if pf.format == 0:
            if key != 'format':
                raise TableError(lineno, 'missing "format = %d" line before "%s"' % (FORMAT, key))
            if not _INT_RE.fullmatch(value) or int(value) < 1:
                raise TableError(lineno, 'bad format "%s"' % value)
            pf.format = int(value)
            if pf.format > FORMAT:
                pf.too_new = True
                raise TableError(lineno, 'format %d is newer than this reader (%d)' % (pf.format, FORMAT))
            continue
        if not value:
            raise TableError(lineno, 'key "%s" without a value' % key)
        try:
            if section is None:
                if key == 'delete':
                    n = lower(value)
                    if not _NAME_RE.fullmatch(n):
                        raise ValueError('bad rule name "%s"' % value)
                    pf.deletes.append((n, lineno))
                elif key == 'format':
                    raise ValueError('second format line')
                else:
                    raise ValueError('unknown key "%s" outside a section' % key)
            elif section[0] in ('class', 'material'):
                obj = section[1]
                if section[0] == 'material' and key == 'class':
                    if obj.cls is not None:
                        raise ValueError('duplicate key "class"')
                    n = lower(value)
                    if not _NAME_RE.fullmatch(n):
                        raise ValueError('bad class name "%s"' % value)
                    obj.cls, obj.class_line = n, lineno
                else:
                    if key in obj.key_lines:
                        raise ValueError('duplicate key "%s"' % key)
                    if not set_class_key(obj.values, key, value):
                        raise ValueError('unknown key "%s" in [%s]' % (key, section[0]))
                    obj.key_lines[key] = lineno
            elif section[0] == 'rule':
                r = section[1]
                if key == 'class':
                    if r.cls is not None:
                        raise ValueError('duplicate key "class"')
                    n = lower(value)
                    if not _NAME_RE.fullmatch(n):
                        raise ValueError('bad class name "%s"' % value)
                    r.cls, r.class_line = n, lineno
                elif key in PATTERN_FIELDS:
                    r.inc.setdefault(key, []).extend(parse_patterns(value))
                elif key.startswith('not.') and key[4:] in PATTERN_FIELDS:
                    r.exc.setdefault(key[4:], []).extend(parse_patterns(value))
                elif key == 'when':
                    for t in split_ws(lower(value)):
                        neg = t.startswith('!')
                        b = t[1:] if neg else t
                        if b in FLAG_BIT:
                            r.when.append((neg, 'flag', FLAG_BIT[b], None, None))
                            continue
                        m = _COND_RE.fullmatch(b)
                        if not m:
                            raise ValueError('unknown condition "%s"' % t)
                        x = parse_number(m.group(3), None, None, 'condition ' + m.group(1))
                        r.when.append((neg, 'num', m.group(1), m.group(2), x))
                elif key == 'priority':
                    if r.has_priority:
                        raise ValueError('duplicate key "priority"')
                    if not _INT_RE.fullmatch(value) or not -1000 <= int(value) <= 1000:
                        raise ValueError('bad priority "%s" (integer -1000..1000)' % value)
                    r.priority, r.has_priority = int(value), True
                else:
                    raise ValueError('unknown key "%s" in [rule]' % key)
            else:  # fallback
                if key not in FALLBACK_KEYS:
                    raise ValueError('unknown key "%s" in [fallback]' % key)
                if key in pf.fallback:
                    raise ValueError('duplicate key "%s"' % key)
                tok = split_ws(value)
                if key in ('gloss.coat', 'gloss.ramp'):
                    v = tuple(_nums(tok, 2, 0, 1, key))
                    if key == 'gloss.ramp' and not v[0] < v[1]:
                        raise ValueError('gloss.ramp needs lo < hi')
                else:
                    v = _nums(tok, 1, 0, 1, key)[0]
                pf.fallback[key] = v
        except ValueError as e:
            raise TableError(lineno, str(e))
    if pf.format == 0:
        raise TableError(lineno if lineno else 1, 'missing "format = %d" line' % FORMAT)
    close(section)


# ----------------------------------------------------------------------------------------------- table

NONE_CLASS = Values()


class Result:
    __slots__ = ('source', 'name', 'cls', 'file', 'line', 'values')

    def __init__(self, source='-', name='-', cls='-', file='', line=0, values=None):
        self.source, self.name, self.cls, self.file, self.line = source, name, cls, file, line
        self.values = values if values is not None else NONE_CLASS

    def tag(self):
        return '-' if self.source == '-' else '%s:%s' % (self.source, self.name)

    def format(self):
        """'<tag>\t<class>\t<values>', identical to MaterialTable::FormatResult."""
        return '%s\t%s\t%s' % (self.tag(), self.cls, self.values.format())


class Query:
    def __init__(self, tex='', mat='', mesh='', shape='', stable_key='', smooth=1.0, speclevel=1.0, flags=0,
                 gloss=None, root='', env=''):
        self.root, self.env = normalize(root), normalize(env)
        self.tex, self.mat, self.mesh, self.shape = normalize(tex), normalize(mat), normalize(mesh), normalize(shape)
        self.stable_key = lower(stable_key)
        self.smooth, self.speclevel = f32(smooth), f32(speclevel)
        self.flags = flags
        self.gloss = (f32(gloss[0]), f32(gloss[1])) if gloss is not None else None

    def field(self, name):
        if name == 'any':
            return self.tex + '|' + self.shape
        return getattr(self, name)


def _cond(q, c):
    neg, kind, arg, op, x = c
    if kind == 'flag':
        return ((q.flags & arg) != 0) != neg
    if arg in ('gloss.p10', 'gloss.p50'):
        if q.gloss is None:
            return False
        v = q.gloss[0] if arg == 'gloss.p10' else q.gloss[1]
    else:
        v = q.smooth if arg == 'smooth' else q.speclevel
    r = v >= x if op == '>=' else v < x
    return r != neg


def rule_matches(r, q):
    for fld in PATTERN_FIELDS:
        ps = r.inc.get(fld)
        if ps:
            s = q.field(fld)
            if not any(p.match(s) for p in ps):
                return False
    for fld in PATTERN_FIELDS:
        ps = r.exc.get(fld)
        if ps:
            s = q.field(fld)
            if any(p.match(s) for p in ps):
                return False
    return all(_cond(q, c) for c in r.when)


class Table:
    def __init__(self):
        self.classes = {'none': NONE_CLASS}
        self.class_src = {'none': ('built-in', 0)}
        self.rules = []          # sorted, tried in this order
        self.materials = {}
        self.fallback = {'gloss.coat': (f32(0.25), f32(0.20)), 'gloss.ramp': (f32(0.25), f32(0.45)),
                         'smooth.min': f32(0.70), 'speclevel.min': f32(0.30)}
        self.fallback_values = None
        self.files = []          # (name, rules, classes, materials)
        self.warnings = []       # (file, line, message)

    def classify(self, q, use_fallback=True):
        if q.stable_key and q.stable_key in self.materials:
            m = self.materials[q.stable_key]
        else:
            m = self.materials.get(q.tex) if q.tex else None
        if m is not None:
            if m.cls is not None:
                return Result('material', m.key, m.cls, m.file, m.line, self.classes[m.cls])
            return Result('material', m.key, '(inline)', m.file, m.line, m.values)
        for r in self.rules:
            if rule_matches(r, q):
                return Result('rule', r.name, r.cls, r.file, r.line, self.classes[r.cls])
        if use_fallback:
            fb = self.fallback_class(q)
            vals = self.fallback_values if fb in ('fb-gloss', 'fb-ramp') else NONE_CLASS
            return Result('fallback', fb, '-', '', 0, vals)
        return Result()

    def fallback_class(self, q):
        if any(q.flags & FLAG_BIT[f] for f in FALLBACK_FX_FLAGS):
            return 'fb-none-fx'
        if not q.flags & FLAG_BIT['specmap']:
            return 'fb-none-nomap'
        if not q.flags & FLAG_BIT['specflag'] or q.speclevel < self.fallback['speclevel.min']:
            return 'fb-none-dull'
        if q.flags & FLAG_BIT['metal']:
            return 'fb-none-metal'
        if q.smooth < self.fallback['smooth.min']:
            return 'fb-rough'
        if q.smooth >= f32(FALLBACK_RAMP_SMOOTH):
            return 'fb-ramp'
        return 'fb-gloss'


def build(parsed):
    """Layer parsed files (in load order). Rejected files are skipped whole.
    Returns (Table, errors[(file, line, msg)])."""
    errors = [(p.name, p.error[0], p.error[1]) for p in parsed if p.error]
    acc = [p for p in parsed if not p.error]
    while True:
        names = {'none'}
        for p in acc:
            names.update(p.classes)
        bad = []
        for p in acc:
            for r in p.rules:
                if r.cls not in names:
                    bad.append((p, r.class_line, 'unknown class "%s"' % r.cls))
                    break
            else:
                for m in p.materials.values():
                    if m.cls is not None and m.cls not in names:
                        bad.append((p, m.class_line, 'unknown class "%s"' % m.cls))
                        break
        if not bad:
            break
        for p, line, msg in bad:
            p.error = (line, msg)
            errors.append((p.name, line, msg))
        acc = [p for p in acc if not p.error]

    t = Table()
    entries = []   # [priority, layer, index, RuleDef]
    for layer, p in enumerate(acc):
        for name, line in p.deletes:
            hit = [e for e in entries if e[3].name == name]
            if not hit:
                t.warnings.append((p.name, line, 'delete: no rule "%s" in an earlier file' % name))
            entries = [e for e in entries if e[3].name != name]
        for c in p.class_order:
            t.classes[c] = p.classes[c].values
            t.class_src[c] = (p.name, p.classes[c].line)
        for idx, r in enumerate(p.rules):
            old = [e for e in entries if e[3].name == r.name]
            if old:   # whole-section replacement, in the original place
                old[0][0] = r.priority
                old[0][3] = r
            else:
                entries.append([r.priority, layer, idx, r])
        for k, m in p.materials.items():
            t.materials[k] = m
        for k, v in p.fallback.items():
            t.fallback[k] = v
        t.files.append((p.name, len(p.rules), len(p.classes), len(p.materials)))
    entries.sort(key=lambda e: (-e[0], -e[1], e[2]))
    t.rules = [e[3] for e in entries]
    fv = Values()
    fv.coat = t.fallback['gloss.coat']
    fv.ramp = t.fallback['gloss.ramp']
    fv.noramp = 'none'
    t.fallback_values = fv
    return t, errors


def read_text(path):
    with open(path, 'rb') as f:
        return f.read().decode('latin-1')


def expand(paths):
    """Files in the order given; a directory gives its *.txt files sorted by lower-case name."""
    out = []
    for p in paths:
        if os.path.isdir(p):
            fs = [f for f in os.listdir(p) if lower(f).endswith('.txt') and os.path.isfile(os.path.join(p, f))]
            out += [os.path.join(p, f) for f in sorted(fs, key=lower)]
        else:
            out.append(p)
    return out


def load(paths):
    parsed = [parse_text(os.path.basename(p), read_text(p)) for p in expand(paths)]
    return build(parsed)


def load_or_die(paths):
    t, errors = load(paths)
    if errors:
        for f, l, m in errors:
            print('%s:%d: %s' % (f, l, m))
        raise SystemExit('table rejected')
    return t
