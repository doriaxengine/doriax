#!/usr/bin/env python3
"""
Parses LuaBridge binding files to generate engine_api_suggestions.h
This is invoked at build time by CMake.

It scans engine/core/script/binding/*.cpp for:
  - beginNamespace / addVariable  → enums
  - beginClass / deriveClass      → classes
  - addConstructor                → constructors
  - addFunction / addStaticFunction → methods
  - addProperty / addStaticProperty → properties

A binding whose first line has a "// deprecated" comment and a [[deprecated]]
C++ method are never suggested; the Lua stubs mark such bindings ---@deprecated.
"""

import re
import sys
import os
import glob
import json
import shutil
import textwrap

# ── Regex patterns ──────────────────────────────────────────────────────────

# Metamethods Lua stubs type, by their LuaLS name
LUA_OPERATORS = {'__add': 'add', '__sub': 'sub', '__mul': 'mul', '__div': 'div', '__unm': 'unm'}
RE_OPERATOR = re.compile(r'([A-Za-z0-9_:<>]+)\s*[&*]?\s+operator\s*([+\-*/])\s*\(([^)]*)\)')
# &divide<Vector3, float>, the last type is the operand
RE_FREE_OPERATOR = re.compile(r'&\w+<(?:\w+,\s*)?(\w+)>')

RE_NAMESPACE_BEGIN = re.compile(r'\.beginNamespace\(\s*"([^"]+)"\s*\)')
RE_NAMESPACE_END = re.compile(r'\.endNamespace\(\)')
RE_ADD_VARIABLE = re.compile(r'\.addVariable\(\s*"([^"]+)"')
RE_ADD_VARIABLE_VALUE = re.compile(r'\.addVariable\(\s*"([^"]+)"\s*,\s*([A-Za-z0-9_:]+)\s*\)')

RE_BEGIN_CLASS = re.compile(
    r'\.beginClass\s*<\s*([^>]+?)\s*>\s*\(\s*"([^"]+)"\s*\)'
)
RE_DERIVE_CLASS = re.compile(
    r'\.deriveClass\s*<\s*([^,>]+?)\s*,\s*(.+?)\s*>\s*\(\s*"([^"]+)"\s*\)'
)
RE_END_CLASS = re.compile(r'\.endClass\(\)')

RE_ADD_CONSTRUCTOR = re.compile(r'\.addConstructor\s*<([^>]+)>')

RE_ADD_FUNCTION = re.compile(r'\.addFunction\(\s*"([^"]+)"')
RE_ADD_STATIC_FUNCTION = re.compile(r'\.addStaticFunction\(\s*"([^"]+)"')

RE_ADD_PROPERTY = re.compile(r'\.addProperty\(\s*"([^"]+)"')
RE_ADD_STATIC_PROPERTY = re.compile(r'\.addStaticProperty\(\s*"([^"]+)"')
# Static property read through an accessor, like &Engine::getDeltatime
RE_STATIC_ACCESSOR = re.compile(r'&[A-Za-z0-9_]+::(?:get|is|has)[A-Z]')

# Property getters: a cast naming the return type, or a plain member pointer
RE_GETTER_CAST = re.compile(r'\((.+?)\([A-Za-z0-9_]+::\*\)')
RE_GETTER_MEMBER = re.compile(r'&([A-Za-z0-9_]+)::([A-Za-z0-9_]+)$')
# Containers LuaBridge pushes as a new table
RE_TABLE_CONTAINER = re.compile(r'(?:vector|array|list|map|unordered_map|NothrowMap|set|pair|tuple)\s*<')
# Lambda binding with a trailing return type: [] (const T& self, ...) -> Type {
RE_LAMBDA_SIGNATURE = re.compile(r'\[\]\s*\(([^)]*)\)\s*->\s*([^{]+?)\s*\{')
# An old name kept for older scripts: .addProperty("old", ...) // deprecated, use new
RE_DEPRECATED = re.compile(r'//\s*deprecated\b')

EXCLUDED_HEADER_METHODS = {
    ('EntityHandle', 'addComponent'),
    ('EntityHandle', 'removeComponent'),
    ('EntityHandle', 'getComponent'),
    ('EntityRegistry', 'addComponent'),
    ('EntityRegistry', 'removeComponent'),
    ('EntityRegistry', 'getComponent'),
    ('EntityRegistry', 'findComponent'),
    ('EntityRegistry', 'findComponentFromIndex'),
    ('EntityRegistry', 'getComponentFromIndex'),
    ('EntityRegistry', 'getComponentId'),
    ('EntityRegistry', 'getComponentArray'),
}


class APISymbol:
    """Represents one symbol in the engine API."""
    __slots__ = ('name', 'kind', 'detail', 'parent', 'getter', 'signature', 'bound', 'shared', 'readonly', 'accessor', 'boolean',
                 'mutator', 'cpp_read', 'cpp_write', 'callee', 'cpp_result', 'overloads', 'cpp_class', 'base', 'lua_signature',
                 'deprecated', 'lua_only', 'cpp_pointers', 'lambdas', 'lua_overloads', 'extra_details')

    def __init__(self, name, kind, detail='', parent='', getter='', signature=None, bound=None, shared=False, readonly=False, accessor=''):
        self.name = name
        self.kind = kind
        self.detail = detail
        self.parent = parent
        self.getter = getter  # getter of a writable property
        self.signature = signature  # (params, return) of a lambda binding
        self.bound = bound  # parameter types of the overload Lua gets, None when the binding names none
        self.shared = shared  # a static property, read on the class
        self.readonly = readonly  # bound with a getter and nothing to set it
        self.accessor = accessor  # what a property is read through, whatever else it is bound with
        self.boolean = False  # a property that holds true or false
        self.mutator = ''  # what a property is set through
        self.cpp_read = ''  # the symbol in C++: a member, a call or a value
        self.cpp_write = ''  # the setter of a property, '=' for a data member
        self.callee = None  # (class, member) a function binding calls
        self.cpp_result = ''  # what the C++ read gives: '*' a pointer, '&' a reference, '' a value
        self.overloads = []  # parameter types of every overload Lua gets
        self.cpp_class = ''  # of a class: its C++ name and base
        self.base = ''
        self.lua_signature = None  # (params, return) the Lua stubs show
        self.deprecated = False  # an old name, kept for older scripts
        self.lua_only = False  # a method C++ calls with other parameters
        self.cpp_pointers = ''  # numbers of the parameters C++ takes as a pointer to a class
        self.lambdas = []  # (params, return or None, body) of each lambda argument
        self.lua_overloads = []  # (params, return) of every signature Lua gets
        self.extra_details = []  # extra overload rows for the code editor

    def __repr__(self):
        return f'APISymbol({self.name!r}, {self.kind!r})'


def parse_binding_file(filepath):
    """Parse a single LuaBridge binding .cpp file."""
    symbols = []
    with open(filepath, 'r') as f:
        content = f.read()
    _record_stack_comments(content)
    deprecated = {i for i, line in enumerate(content.split('\n')) if RE_DEPRECATED.search(line)}

    # Remove C++ comments, keeping the line numbers
    content = re.sub(r'//.*', '', content)
    content = re.sub(r'/\*.*?\*/', lambda m: '\n' * m.group(0).count('\n'), content, flags=re.DOTALL)

    # ── Parse enums (namespace-based) ───────────────────────────────────
    ns_pattern = re.compile(
        r'\.beginNamespace\(\s*"([^"]+)"\s*\)(.*?)\.endNamespace\(\)',
        re.DOTALL
    )
    for m in ns_pattern.finditer(content):
        ns_name = m.group(1)
        ns_body = m.group(2)

        # Skip internal FunctionSubscribe namespaces
        if 'FunctionSubscribe' in ns_name:
            continue

        values = RE_ADD_VARIABLE.findall(ns_body)
        cpp_values = dict(RE_ADD_VARIABLE_VALUE.findall(ns_body))
        if values:
            symbols.append(APISymbol(ns_name, 'Enum', f'enum {ns_name}'))
            for val_name in values:
                member = APISymbol(
                    val_name, 'EnumMember', f'{ns_name}.{val_name}', ns_name
                )
                member.cpp_read = cpp_values.get(val_name, '')
                symbols.append(member)

    # ── Parse classes ───────────────────────────────────────────────────
    # We process the file line-by-line with state tracking
    lines = content.split('\n')
    current_class = None
    current_lua_name = None
    current_base = None
    current_constructors = []
    pending_constructor = None

    for index, line in enumerate(lines):
        stripped = line.strip()

        if pending_constructor is not None:
            pending_constructor += ' ' + stripped
            if _constructor_ready(pending_constructor):
                current_constructors.extend(
                    _parse_constructor_details(pending_constructor, current_lua_name)
                )
                pending_constructor = None
            continue

        # beginClass
        m = RE_BEGIN_CLASS.search(stripped)
        if m:
            current_class = m.group(1).strip()
            current_lua_name = m.group(2)
            current_base = None
            current_constructors = []
            pending_constructor = None
            continue

        # deriveClass
        m = RE_DERIVE_CLASS.search(stripped)
        if m:
            current_class = m.group(1).strip()
            current_base = m.group(2).strip()
            current_lua_name = m.group(3)
            current_constructors = []
            pending_constructor = None
            continue

        # endClass
        if RE_END_CLASS.search(stripped):
            if current_lua_name:
                base_info = f' : {current_base}' if current_base else ''
                detail = f'class {current_lua_name}{base_info}'
                cls = APISymbol(current_lua_name, 'Class', detail)
                cls.cpp_class = current_class
                cls.base = current_base or ''
                symbols.append(cls)
                for constructor_detail in current_constructors:
                    symbols.append(APISymbol(
                        current_lua_name, 'Constructor',
                        constructor_detail, current_lua_name
                    ))
            current_class = None
            current_lua_name = None
            current_base = None
            current_constructors = []
            pending_constructor = None
            continue

        if not current_lua_name:
            continue

        # Constructor template may span lines or nest '>'
        if '.addConstructor' in stripped:
            pending_constructor = stripped
            if _constructor_ready(pending_constructor):
                current_constructors.extend(
                    _parse_constructor_details(pending_constructor, current_lua_name)
                )
                pending_constructor = None
            continue

        # Static function
        m = RE_ADD_STATIC_FUNCTION.search(stripped)
        if m:
            fname = m.group(1)
            if not fname.startswith('__'):
                text = _binding_text(lines, index)
                static = APISymbol(
                    fname, 'StaticMethod',
                    f'{current_lua_name}.{fname}()', current_lua_name,
                    bound=_bound_types(text)
                )
                static.overloads = _bound_type_lists(text)
                static.lambdas = _binding_lambdas(text, False)
                callee = _cpp_callee(text[m.end():])
                if callee:
                    static.cpp_read = f'{callee[0]}::{callee[1]}'
                    static.callee = callee
                static.deprecated = index in deprecated
                symbols.append(static)
            continue

        # Member function
        m = RE_ADD_FUNCTION.search(stripped)
        if m:
            fname = m.group(1)
            text = _binding_text(lines, index)
            if fname in LUA_OPERATORS:
                operator = APISymbol(fname, 'Operator', '', current_lua_name)
                # vectorMul takes a number or a vector
                if 'vectorMul<' in text:
                    operator.overloads = [['float'], [current_class]]
                else:
                    operator.overloads = [[t] for t in RE_FREE_OPERATOR.findall(text)] or _bound_type_lists(text)
                symbols.append(operator)
            if not fname.startswith('__'):
                method = APISymbol(
                    fname, 'Method',
                    f'{current_lua_name}:{fname}()', current_lua_name,
                    getter=_bound_member(text[m.end():]),
                    signature=_lambda_signature(stripped[m.end():]),
                    bound=_bound_types(text)
                )
                method.overloads = _bound_type_lists(text)
                method.lambdas = _binding_lambdas(text, True)
                callee = _cpp_callee(text[m.end():])
                if callee:
                    method.cpp_read = callee[1]
                    method.callee = callee
                method.deprecated = index in deprecated
                symbols.append(method)
            continue

        # Static property
        m = RE_ADD_STATIC_PROPERTY.search(stripped)
        if m:
            pname = m.group(1)
            if not pname.startswith('__'):
                bound_text = _binding_text(lines, index)[m.start():]
                _record_nested_enum(current_lua_name, pname, bound_text)
                args = _call_arguments(bound_text)
                # an event takes the Lua function through a lua_State setter
                if len(args) > 2 and 'lua_State' in args[2]:
                    kind = 'Event'
                elif '[]' in stripped or RE_STATIC_ACCESSOR.search(stripped):
                    kind = 'Property'  # Lua-only, read through an accessor or a lambda
                else:
                    kind = 'Constant'
                shared = APISymbol(
                    pname, kind,
                    f'{current_lua_name}.{pname}', current_lua_name,
                    shared=True,
                    readonly=_getter_only(args),
                    accessor=_accessor(args)
                )
                shared.mutator = args[2].strip() if len(args) > 2 else ''
                shared.deprecated = index in deprecated
                symbols.append(shared)
            continue

        # Member property
        m = RE_ADD_PROPERTY.search(stripped)
        if m:
            pname = m.group(1)
            if not pname.startswith('__'):
                args = _call_arguments(stripped[m.start():])
                bound_args = _call_arguments(_binding_text(lines, index)[m.start():])
                member = APISymbol(
                    pname, 'Property',
                    f'{current_lua_name}.{pname}', current_lua_name,
                    getter=args[1] if len(args) > 2 else '',
                    readonly=_getter_only(bound_args),
                    accessor=_accessor(bound_args)
                )
                member.mutator = bound_args[2].strip() if len(bound_args) > 2 else ''
                member.deprecated = index in deprecated
                symbols.append(member)
            continue

    return symbols


def kind_to_suggestion_kind(kind):
    """Map our internal kind to SuggestionKind enum."""
    mapping = {
        'Class': 'Class',
        'Constructor': 'Class',
        'Enum': 'Enum',
        'EnumMember': 'EnumMember',
        'Method': 'Method',
        'CppMethod': 'CppMethod',  # C++ only; kept distinct so Lua consumers can drop it
        'StaticMethod': 'Function',
        'Property': 'Property',
        'Constant': 'Constant',
        'Event': 'Property',
    }
    return mapping.get(kind, 'Variable')


def _skip_string(text, i):
    """Index after a quote at i, including escapes."""
    quote = text[i]
    i += 1
    while i < len(text):
        if text[i] == '\\':
            i += 2
            continue
        if text[i] == quote:
            return i + 1
        i += 1
    return i


def _extract_class_body(text, start):
    """Extract a brace-delimited class body starting from the '{' at position start."""
    depth = 0
    i = start
    while i < len(text):
        c = text[i]
        if c in '"\'':
            i = _skip_string(text, i)
            continue
        if c == '{':
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0:
                return text[start + 1:i]
        i += 1
    return ''


RE_ACCESS_SPECIFIER = re.compile(r'(public|protected|private)\s*:(?!:)')


def _public_declarations(body, default_public):
    """Every public section of a class body at its own depth; nested bodies are emptied to '{}'."""
    out = []
    public = default_public
    depth = 0
    i = 0
    while i < len(body):
        c = body[i]
        if c in '"\'':
            end = _skip_string(body, i)
            if depth == 0 and public:
                out.append(body[i:end])
            i = end
            continue
        if c == '{':
            if depth == 0 and public:
                out.append(c)
            depth += 1
        elif c == '}':
            depth -= 1
            if depth == 0 and public:
                out.append(c)
        elif depth == 0:
            m = RE_ACCESS_SPECIFIER.match(body, i) if c == 'p' else None
            if m and (i == 0 or not (body[i - 1].isalnum() or body[i - 1] == '_')):
                public = m.group(1) == 'public'
                i = m.end()
                continue
            if public:
                out.append(c)
        i += 1
    return ''.join(out)


def _simplify_param(param):
    """Simplify a C++ parameter to 'Type name' form, stripping const/ref/ptr qualifiers."""
    p = param.strip()
    if not p:
        return ''
    # Remove 'const' prefix
    p = re.sub(r'\bconst\s+', '', p)
    # Remove trailing const
    p = re.sub(r'\s+const$', '', p)
    # Remove std:: prefix
    p = re.sub(r'\bstd::', '', p)
    # Remove reference/pointer from type: 'string&' -> 'string'
    p = re.sub(r'\s*[&*]+\s*', ' ', p)
    # Collapse whitespace
    p = re.sub(r'\s+', ' ', p).strip()
    return p


def _simplify_return_type(ret):
    """Reduce a C++ return type to a bare type name, or '' to omit it.

    Returns '' for void and for anything that doesn't look like a clean type,
    so a misparsed signature never injects garbage into a suggestion detail.
    """
    if not ret:
        return ''
    t = re.sub(r'\b(?:virtual|inline|static|constexpr|noexcept|const)\b', ' ', ret)
    t = re.sub(r'\bstd::', '', t)
    # a Lua value of any type
    t = re.sub(r'\bluabridge::LuaRef\b', 'any', t)
    t = re.sub(r'[&*]+', ' ', t)
    t = re.sub(r'\s+', ' ', t).strip()
    if not t or t == 'void':
        return ''
    # Reject control-flow/statement keywords that leak in when the method regex
    # accidentally matches a call inside an inline body (e.g. 'return Foo(...)').
    if t.split()[0] in _RETURN_TYPE_REJECT:
        return ''
    # Accept function types like function<float(float)>, reject stray brackets or initializers
    if not re.match(r'^[A-Za-z_][A-Za-z0-9_:<>,() ]*$', t):
        return ''
    if re.search(r'(?<!:):(?!:)', t):
        return ''
    if t.count('(') != t.count(')') or t.count('<') != t.count('>'):
        return ''
    return t


_RETURN_TYPE_REJECT = {
    'return', 'if', 'else', 'for', 'while', 'switch', 'case', 'do',
    'break', 'continue', 'goto', 'using', 'typedef', 'friend', 'template',
}


def _getter_return_type(getter, cpp_methods):
    """C++ return type of a property getter, or '' when unknown."""
    m = RE_GETTER_CAST.match(getter)
    if m:
        return m.group(1)
    m = RE_GETTER_MEMBER.match(getter)
    if not m:
        return ''
    # Data members are not in cpp_methods: Lua gets a reference to them
    overloads = cpp_methods.get(m.group(1), {}).get(m.group(2), [])
    return next((ret for params, ret in overloads if not params), '')


def _accessor(args):
    """What a property binding reads through: the argument after the name."""
    return args[1].strip() if len(args) > 1 else ''


def _is_bool_property(accessor, cpp_methods, bool_members):
    """Whether a property read through accessor holds a bool."""
    if _simplify_return_type(_getter_return_type(accessor, cpp_methods)) == 'bool':
        return True
    m = RE_GETTER_MEMBER.match(accessor)
    return bool(m) and m.group(2) in bool_members.get(m.group(1), set())


def _copied_type(ret, class_names):
    """Type Lua gets as a copy from a getter returning ret, or ''."""
    t = _simplify_return_type(ret)
    # Containers always become a new table, bound classes only when returned by value
    if RE_TABLE_CONTAINER.match(t) or (t in class_names and not re.search(r'[&*]', ret)):
        return t
    return ''


def _lambda_signature(text):
    """(params, return) of a lambda binding, which wins over the C++ header's."""
    m = RE_LAMBDA_SIGNATURE.search(text)
    if not m:
        # a lambda returning self->getSystem<UISystem>()
        m = re.search(r'\[\]\s*\([^)]*\)\s*\{\s*return\s+self->get[A-Za-z]*<([A-Za-z0-9_:]+)>\(\)', text)
        return ('', m.group(1) + '*') if m else None
    # Lua passes neither self nor the lua_State
    params = [p for p in m.group(1).split(',')[1:] if 'lua_State' not in p]
    return _simplify_params(','.join(params)), m.group(2)


RE_GETTER_FUNCTION = re.compile(r'&\s*[A-Za-z0-9_:]+::(?:get|is|has|can)[A-Z]|\[[^\]]*\]\s*\(|\(\s*\*\s*\)|::\s*\*\s*\)')


def _getter_only(args):
    """Whether a property binding gives Lua nothing to set: one function after the name.

    A pointer to a data member, the other one-argument form, is written through.
    """
    return len(args) == 2 and bool(RE_GETTER_FUNCTION.search(args[1]))


RE_BOUND_MEMBER = re.compile(r'&\s*[A-Za-z0-9_]+::([A-Za-z0-9_]+)')


def _bound_member(text):
    """The C++ method a binding names first, which the Lua name may differ from."""
    m = RE_BOUND_MEMBER.search(text)
    return m.group(1) if m else ''


RE_MEMBER_POINTER = re.compile(r'&\s*([A-Za-z0-9_]+)::([A-Za-z0-9_]+)\s*$')
RE_CALLEE = re.compile(r'&\s*([A-Za-z0-9_]+)::([A-Za-z0-9_]+(?:<[A-Za-z0-9_:]+>)?)\s*[,)]')
RE_CONSTANT_COPY = re.compile(r'constantCopy<[^,]+,\s*([A-Za-z0-9_:]+)\s*>')
RE_VALUE_LAMBDA = re.compile(r'^\[\]\s*\(\s*\)\s*(?:->\s*[\w:<> ]+?)?\s*\{\s*return\s+([A-Za-z0-9_:]+)\s*;\s*\}$')
RE_ACCESSOR_NAME = re.compile(r'^(?:get|is|has|can|set)[A-Z]')


def _member_pointer(arg):
    """(class, member) of an &C::m argument, cast or not; None for anything else."""
    m = RE_MEMBER_POINTER.search(arg.strip())
    return (m.group(1), m.group(2)) if m and '[' not in arg else None


def _cpp_callee(text):
    """(class, member) a function binding calls, None when a lambda stands first."""
    m = RE_CALLEE.search(text)
    lam = text.find('[')
    if not m or (0 <= lam < m.start()) or m.group(2) == 'operator':
        return _raw_callee(text)
    return m.group(1), m.group(2)


# lua_CFunction wrappers that read a Lua table for an engine method
RAW_CPP_CALLEES = {
    'destroyLuaEntities': ('EntityRegistry', 'destroyEntities'),
}
RE_RAW_CALLEE = re.compile(r'&\s*([A-Za-z0-9_]+)\s*[,)]')


def _raw_callee(text):
    """(class, member) of a wrapper in RAW_CPP_CALLEES, None for any other."""
    m = RE_RAW_CALLEE.search(text)
    return RAW_CPP_CALLEES.get(m.group(1)) if m else None


def _is_cpp_method(cls, name, cpp_methods, method_names, bool_members):
    """Whether C::name is a method rather than a data member."""
    if name in cpp_methods.get(cls, {}):
        return True
    if name in bool_members.get(cls, set()):
        return False
    return name in method_names and bool(RE_ACCESSOR_NAME.match(name))


def _cpp_property(symbol, cpp_methods, method_names, bool_members):
    """(read, write) of a property in C++: a getter call or a member, and its setter or '='."""
    read = write = ''
    accessor = symbol.accessor
    getter = _member_pointer(accessor)
    scope = (lambda c: c + '::') if symbol.shared else (lambda c: '')
    if getter:
        method = _is_cpp_method(getter[0], getter[1], cpp_methods, method_names, bool_members)
        read = scope(getter[0]) + getter[1] + ('()' if method else '')
        if not method and not symbol.mutator and not symbol.shared:
            write = '='
    elif symbol.shared:
        # the template's comma splits it in two
        m = RE_CONSTANT_COPY.search(accessor + ', ' + symbol.mutator) or RE_VALUE_LAMBDA.match(accessor)
        return (m.group(1) if m else ''), ''
    setter = _member_pointer(symbol.mutator) if symbol.mutator else None
    if read and setter:
        method = _is_cpp_method(setter[0], setter[1], cpp_methods, method_names, bool_members)
        write = scope(setter[0]) + setter[1] if method else '='
    return read, write


def _result_kind(ret):
    """'*' for a pointer return type, '&' for a reference C++ can change through, '' for a value."""
    if '*' in ret:
        return '*'
    if '&' in ret and not re.search(r'\bconst\b', ret):
        return '&'
    return ''


def _callee_overload(symbol, cpp_methods):
    """(params, return) in C++ of the member a function binding calls, '' when unknown."""
    cls, member = symbol.callee
    # the header list leaves it out; it gives the component itself
    if member.startswith('getComponent<'):
        return '', 'T&'
    overloads = cpp_methods.get(cls, {}).get(member) or cpp_methods.get(symbol.parent, {}).get(member, [])
    if not overloads:
        return '', ''
    if symbol.bound is not None:
        return _bound_overload(overloads, symbol.bound)
    return min(overloads, key=lambda o: len(o[0]))


def _paren_delta(code):
    """Net '(' count in code, ignoring string literals."""
    delta = 0
    quote = ''
    i = 0
    while i < len(code):
        c = code[i]
        if quote:
            if c == '\\':
                i += 2
                continue
            if c == quote:
                quote = ''
        elif c in '"\'':
            quote = c
        elif c == '(':
            delta += 1
        elif c == ')':
            delta -= 1
        i += 1
    return delta


def _binding_text(lines, index):
    """Full add call across continuation lines until its parentheses balance."""
    parts = []
    depth = 0
    for i in range(index, len(lines)):
        code = lines[i].strip()
        if i > index and depth <= 0:
            break
        if not code:
            continue
        parts.append(code)
        depth += _paren_delta(code)
        if depth <= 0:
            break
    return ' '.join(parts)


def _matching_angle(text, open_at):
    """Index of the '>' matching '<' at open_at, or -1."""
    depth = 0
    for i in range(open_at, len(text)):
        if text[i] == '<':
            depth += 1
        elif text[i] == '>':
            depth -= 1
            if depth == 0:
                return i
    return -1


def _constructor_ready(text):
    """Whether an addConstructor template, nested '>' included, is closed."""
    m = re.search(r'\.addConstructor\s*<', text)
    if not m:
        return False
    end = _matching_angle(text, m.end() - 1)
    return end >= 0 and '(' in text[end:]


def _match_paren(text, open_at):
    """Index of the ')' matching '(' at open_at, or -1."""
    depth = 0
    quote = ''
    i = open_at
    while i < len(text):
        c = text[i]
        if quote:
            if c == '\\':
                i += 2
                continue
            if c == quote:
                quote = ''
        elif c in '"\'':
            quote = c
        elif c == '(':
            depth += 1
        elif c == ')':
            depth -= 1
            if depth == 0:
                return i
        i += 1
    return -1


def _lambda_params(raw, instance):
    """Lua-facing parameter list of a lambda; instance lambdas drop self."""
    params = [p.strip() for p in _split_types_raw(raw) if p.strip() and p.strip() != 'void']
    if instance and params:
        params = params[1:]
    params = [p for p in params if 'lua_State' not in p]
    cleaned = []
    optional_flags = []
    for param in params:
        # nil is a valid Lua value for std::optional
        optional = re.search(r'\boptional\s*<\s*(.+)\s*>\s*([A-Za-z_][A-Za-z0-9_]*)\s*$', param)
        if optional:
            cleaned.append(f'{optional.group(1)} {optional.group(2)} = {{}}')
            optional_flags.append(True)
        else:
            cleaned.append(param)
            optional_flags.append(False)
    # Leading bools right before an optional parameter read as false when omitted
    for i in range(len(cleaned) - 2, -1, -1):
        if optional_flags[i + 1] and not optional_flags[i] and re.match(r'^(?:const\s+)?bool\b', cleaned[i]):
            cleaned[i] += ' = {}'
            optional_flags[i] = True
    return _simplify_params(', '.join(cleaned))


def _parse_lambda_argument(arg, instance):
    """(params, explicit return or None, body) of a lambda argument, else None."""
    arg = arg.strip()
    if not arg.startswith('['):
        return None
    close = arg.find(']')
    if close < 0:
        return None
    rest = arg[close + 1:].lstrip()
    if not rest.startswith('('):
        return None
    end = _match_paren(rest, 0)
    if end < 0:
        return None
    params = _lambda_params(rest[1:end], instance)
    tail = rest[end + 1:].lstrip()
    explicit = None
    if tail.startswith('->'):
        brace = tail.find('{')
        explicit = (tail[2:brace] if brace >= 0 else tail[2:]).strip()
        body = tail[brace:] if brace >= 0 else ''
    elif tail.startswith('{'):
        body = tail
    else:
        return None
    return params, explicit, body


def _binding_lambdas(text, instance):
    """Every lambda passed to one addFunction, in the order Lua tries them."""
    found = []
    for arg in _call_arguments(text)[1:]:
        parsed = _parse_lambda_argument(arg, instance)
        if parsed:
            found.append(parsed)
    return found


def _return_expression(body):
    """First returned expression in body, or None when it returns nothing."""
    match = re.search(r'\breturn\b([^;]*);', body, re.S)
    if not match:
        return None
    return match.group(1).strip()


def _outer_call(expr):
    """(qualifier, name, arity) of the last call at depth 0, or None."""
    depth = 0
    quote = ''
    last = None
    i = 0
    while i < len(expr):
        c = expr[i]
        if quote:
            if c == '\\':
                i += 2
                continue
            if c == quote:
                quote = ''
            i += 1
            continue
        if c in '"\'':
            quote = c
        elif c == '(':
            j = i - 1
            while j >= 0 and (expr[j].isalnum() or expr[j] == '_'):
                j -= 1
            name = expr[j + 1:i]
            qualifier = ''
            if name and j >= 1 and expr[j - 1:j + 1] == '::':
                k = j - 2
                while k >= 0 and (expr[k].isalnum() or expr[k] == '_'):
                    k -= 1
                qualifier = expr[k + 1:j - 1]
            if depth == 0 and name and name not in ('if', 'for', 'while', 'switch'):
                last = qualifier, name, i
            depth += 1
        elif c == ')':
            depth -= 1
        i += 1
    if not last:
        return None
    qualifier, name, paren = last
    close = _match_paren(expr, paren)
    args = expr[paren + 1:close] if close > paren else ''
    count = len([p for p in _split_types_raw(args) if p.strip()])
    return qualifier, name, count


def _infer_lambda_return(body, symbol, cpp_methods):
    """C++ return type of a lambda without a trailing return type."""
    expr = _return_expression(body)
    if expr is None or not expr or expr == 'nullptr':
        return ''
    system = re.search(r'get[A-Za-z]*\s*<\s*([A-Za-z0-9_:]+)\s*>\s*\(\s*\)\s*(?:\.get\s*\(\s*\))?\s*$', expr)
    if system:
        return system.group(1) + '*'
    if 'LuaRef' in expr:
        return 'any'
    if expr in ('true', 'false') or re.match(r'^(?:true|false)\b', expr):
        return 'bool'
    held = re.search(r'(?:shared_ptr|unique_ptr)\s*<\s*([A-Za-z0-9_:]+)\s*>', expr)
    if held:
        return held.group(1)
    if expr.startswith('"') or expr.startswith('std::string'):
        return 'const char*'
    call = _outer_call(expr)
    if call:
        qualifier, name, count = call
        classes = ([qualifier] if qualifier else []) + [symbol.parent]
        if symbol.callee:
            classes.append(symbol.callee[0])
        for cls in classes:
            overloads = cpp_methods.get(cls, {}).get(name, [])
            if not overloads:
                continue
            # Match by arity so an earlier overload with a different return does not win
            same_arity = [ret for params, ret in overloads
                          if params.rstrip().endswith('...') or len(_param_types(params)) == count]
            return (same_arity or [overloads[0][1]])[0]
    return 'any'


RE_BOUND_CAST = re.compile(r'\(\s*[\w:<>\s&*]+\(\s*(?:\w+::)?\*\s*\)\s*\(([^()]*)\)')


def _split_types_raw(text):
    """Text split at commas outside templates, parentheses and strings."""
    parts, depth, angle, current = [], 0, 0, ''
    i = 0
    while i < len(text):
        c = text[i]
        if c in '"\'':
            end = _skip_string(text, i)
            current += text[i:end]
            i = end
            continue
        if c in '([':
            depth += 1
        elif c in ')]':
            depth = max(0, depth - 1)
        elif c == '<':
            angle += 1
        elif c == '>' and angle:
            angle -= 1
        if c == ',' and depth == 0 and angle == 0:
            parts.append(current)
            current = ''
        else:
            current += c
        i += 1
    parts.append(current)
    return parts


def _split_types(text):
    """A parameter list split at the commas outside templates."""
    return [_simplify_param(p) for p in _split_types_raw(text) if p.strip() and p.strip() != 'void']


def _bound_type_lists(text):
    """Parameter types of every overload a binding gives Lua, empty when it names none."""
    found = []
    text = text.replace('luabridge::constOverload<', 'luabridge::overload<')
    marker = 'luabridge::overload<'
    start = text.find(marker)
    while start >= 0:
        # templates nest, as overload<std::vector<int>>
        begin = start + len(marker)
        depth, end = 1, begin
        while end < len(text) and depth:
            depth += 1 if text[end] == '<' else (-1 if text[end] == '>' else 0)
            end += 1
        if depth:
            break
        found.append(_split_types(text[begin:end - 1]))
        start = text.find(marker, end)
    if not found:
        m = RE_BOUND_CAST.search(text)
        return [_split_types(m.group(1))] if m else []
    return found


def _bound_types(text):
    """Parameter types of the overload a binding gives Lua, or None when it names none.

    Of several, the one without parameters is preferred, then the one that
    takes a single value (a vector rather than its numbers), else the first.
    """
    found = _bound_type_lists(text)
    if not found:
        return None
    for count in (0, 1):
        for types in found:
            if len(types) == count:
                return types
    return found[0]


def _param_type(param):
    """The type of a simplified 'Type name' parameter."""
    param = param.split('=')[0].strip()
    parts = param.rsplit(' ', 1)
    return parts[0] if len(parts) == 2 else param


def _param_types(params):
    """The types of a parameter list."""
    return [_param_type(p) for p in _split_types(params)]


def _header_overloads(symbol, cpp_methods):
    """Header overloads of the method a binding calls."""
    keys = []
    if symbol.callee:
        keys.append(symbol.callee)
    keys.append((symbol.parent, symbol.name))
    if symbol.getter:
        keys.append((symbol.parent, symbol.getter))
    for cls, method in keys:
        found = cpp_methods.get(cls, {}).get(method)
        if found:
            return found
    return []


def _variadic_params(symbol, body, lambda_params, cpp_methods):
    """Header parameter list when a lambda wraps a variadic C++ function."""
    candidates = list(_header_overloads(symbol, cpp_methods))
    # Only consider calls to the wrapped method itself, not helper calls like Log::print
    for cls, name in re.findall(r'\b([A-Za-z_][A-Za-z0-9_]*)::([A-Za-z_][A-Za-z0-9_]*)\s*\(', body):
        if name == symbol.name or (symbol.getter and name == symbol.getter):
            candidates.extend(cpp_methods.get(cls, {}).get(name, []))
    lambda_types = _param_types(lambda_params)
    for params, _ret in candidates:
        if not params.rstrip().endswith('...'):
            continue
        fixed = params[:params.rfind('...')].rstrip().rstrip(',').strip()
        if _param_types(fixed) == lambda_types:
            return params
    return ''


def _resolve_lambdas(symbol, cpp_methods):
    """(params, return) of each lambda, with inferred return types filled in."""
    resolved = []
    for params, explicit, body in symbol.lambdas:
        variadic = _variadic_params(symbol, body, params, cpp_methods)
        if variadic:
            params = variadic
        if explicit is not None and re.match(r'^(?:const\s+)?void\b', explicit.strip()):
            ret = ''
        elif explicit:
            ret = _simplify_return_type(explicit) or _infer_lambda_return(body, symbol, cpp_methods)
        else:
            ret = _infer_lambda_return(body, symbol, cpp_methods)
        resolved.append((params, ret))
    return resolved


def _bound_overload(overloads, types):
    """The header overload Lua calls, with its parameter names; made of the types alone when none matches."""
    for params, ret in overloads:
        if _param_types(params) == types:
            return params, ret
    returns = overloads[0][1] if overloads else ''
    return ', '.join(f'{t} value{i + 1}' for i, t in enumerate(types)), returns


def _simplify_params(params_str):
    """Simplify a full parameter list string."""
    if not params_str.strip() or params_str.strip() == 'void':
        return ''
    return ', '.join(_split_types(params_str))


def _parse_constructor_details(text, class_name):
    """Extract Lua constructor overload signatures from an addConstructor call."""
    if not class_name:
        return []

    m = re.search(r'\.addConstructor\s*<', text)
    if not m:
        return [f'{class_name}(...)']
    end = _matching_angle(text, m.end() - 1)
    if end < 0:
        return [f'{class_name}(...)']
    raw = text[m.end():end]
    details = []
    seen = set()
    pos = 0
    while True:
        # Match balanced parens so types like std::function<void()> stay intact
        found = re.search(r'\bvoid\s*(?:\(\s*\*\s*\))?\s*\(', raw[pos:])
        if not found:
            break
        open_at = pos + found.end() - 1
        close = _match_paren(raw, open_at)
        if close < 0:
            break
        simplified = _simplify_params(raw[open_at + 1:close])
        detail = f'{class_name}({simplified})'
        if detail not in seen:
            seen.add(detail)
            details.append(detail)
        pos = close + 1

    return details or [f'{class_name}()']


def _call_arguments(text):
    """Top-level arguments of the first call in text, respecting strings and templates."""
    args = []
    arg = ''
    depth = 0
    angle = 0
    i = 0
    while i < len(text):
        c = text[i]
        if c in '"\'':
            end = _skip_string(text, i)
            if depth:
                arg += text[i:end]
            i = end
            continue
        if c in '([{':
            depth += 1
            if depth == 1:
                i += 1
                continue
        elif c in ')]}':
            depth -= 1
            if depth <= 0:
                break
        elif c == '<' and depth:
            angle += 1
        elif c == '>' and depth and angle:
            angle -= 1
        elif c == ',' and depth == 1 and angle == 0:
            args.append(arg.strip())
            arg = ''
            i += 1
            continue
        if depth:
            arg += c
        i += 1
    args.append(arg.strip())
    return args


RE_ENUM_START = re.compile(r'\benum\s+(?:class\s+)?([A-Za-z0-9_]+)\s*(?::[^{;]+)?\{')

# type_headers[name] = header of a class or enum, from the engine core
type_headers = {}
# pointer_members[class] = its public data members that are pointers
pointer_members = {}
# member_types[class][member] = C++ type of a public data member
member_types = {}
# constructors[class] = parameter lists of its public constructors
constructors = {}
# enum_values[enum][member] = its value, when the header gives one
enum_values = {}
# operator_returns[class][(operator, operand type)] = what it gives
operator_returns = {}
# template_methods[(class, method)] = '<T>' of a member template
template_methods = {}
# pointer_params[(class, method, parameters)] = the numbers of those that point to a class
pointer_params = {}
# template_param_names[(class, method)] = type parameters that are not Lua types
template_param_names = {}
# lua_stack_comments[lua name] = parameter lists written above a lua_State binding
lua_stack_comments = {}
# nested_enum_alias['Plane::Side'] = 'Plane_Side', the type of one enumerator
nested_enum_alias = {}
# nested_enum_table[(lua class, property)] = (table type, alias, [(lua, cpp)])
nested_enum_table = {}


def _enum_number(expr, values):
    """An enum initializer of numbers, earlier members, << and |; None for anything else."""
    result = 0
    for term in expr.split('|'):
        operands = []
        for operand in term.split('<<'):
            operand = operand.strip()
            if operand in values:
                operands.append(values[operand])
                continue
            try:
                operands.append(int(operand.rstrip('uUlL'), 0))
            except ValueError:
                return None
        if None in operands or len(operands) > 2:
            return None
        result |= operands[0] << operands[1] if len(operands) == 2 else operands[0]
    return result


def _enum_values(body):
    """Value of each member of an enum body, None where it can't be read."""
    values = {}
    current = -1
    for item in body.split(','):
        name, _, expr = item.partition('=')
        name = name.strip()
        if not re.match(r'^[A-Za-z_][A-Za-z0-9_]*$', name):
            continue
        if expr.strip():
            current = _enum_number(expr, values)
        elif current is not None:
            current += 1
        values[name] = current
    return values


def _data_members(body):
    """(name, type) of the data members a public class body declares."""
    members = []
    body = re.sub(r'^\s*#.*$', '', body, flags=re.M)
    # statements end at ; or at the braces of an inline body
    for statement in re.split(r'[;{}]', body):
        statement = re.sub(r'\s+', ' ', statement).strip()
        if not statement or re.match(r'^(?:typedef|using|friend|enum|class|struct|template|static_assert|operator)\b', statement):
            continue
        # a default value, outside template brackets
        depth = 0
        for i, c in enumerate(statement):
            depth += 1 if c == '<' else (-1 if c == '>' else 0)
            if c == '=' and depth == 0:
                statement = statement[:i].strip()
                break
        if re.sub(r'<[^<>]*(?:<[^<>]*>[^<>]*)*>', '', statement).find('(') >= 0:
            continue
        statement = re.sub(r'^(?:(?:static|inline|mutable|constexpr|const|volatile)\s+)+', '', statement)
        # float x, y declares both
        first, *others = _split_types_raw(statement)
        m = re.match(r'^(.+?[\s*&>])([A-Za-z_][A-Za-z0-9_]*)\s*(?:\[[^\]]*\])?$', first.strip())
        if m:
            members.append((m.group(2), m.group(1).strip()))
            for other in others:
                if re.match(r'^[A-Za-z_][A-Za-z0-9_]*$', other.strip()):
                    members.append((other.strip(), m.group(1).strip()))
    return members


_METHOD_NAME = re.compile(r'([A-Za-z_][A-Za-z0-9_]*)\s*\(')
_METHOD_KEYWORDS = {
    'if', 'for', 'while', 'switch', 'catch', 'return', 'sizeof', 'decltype',
    'static_cast', 'dynamic_cast', 'reinterpret_cast', 'const_cast',
    'static_assert', 'noexcept', 'alignas', 'alignof', 'and', 'or', 'not',
}
_DECLARATION_QUALIFIERS = (
    'virtual', 'inline', 'static', 'constexpr', 'explicit', 'friend',
    'mutable', 'volatile', 'DORIAX_API',
)
_TAIL_WORDS = {'const', 'volatile', 'noexcept', 'override', 'final', 'default', 'delete'}
_COMMENT_TYPES = {
    'script': 'LuaScript', 'function': 'function', 'func': 'function', 'callback': 'function',
    'scene': 'Scene', 'entity': 'Entity', 'name': 'string', 'method': 'string',
    'methodName': 'string', 'tag': 'string', 'plugin': 'string', 'text': 'string',
    'address': 'string', 'bundle': 'string', 'path': 'string',
}


def _parens_balanced(text):
    """Whether parentheses and angle brackets in text pair up, ignoring strings."""
    paren = angle = 0
    i = 0
    while i < len(text):
        c = text[i]
        if c in '"\'':
            i = _skip_string(text, i)
            continue
        if c == '(':
            paren += 1
        elif c == ')':
            paren -= 1
            if paren < 0:
                return False
        elif c == '<':
            angle += 1
        elif c == '>' and angle:
            angle -= 1
        i += 1
    return paren == 0 and angle == 0


def _strip_declaration_prefix(text):
    """(type, template parameter names) of the text in front of a method name."""
    text = re.sub(r'\s+', ' ', text).strip()
    text = re.sub(r'\[\[[^\]]*\]\]', '', text).strip()
    names = []
    if text.startswith('template'):
        open_at = text.find('<')
        if open_at >= 0:
            close = _matching_angle(text, open_at)
            if close >= 0:
                header = text[open_at:close + 1]
                names = re.findall(r'\b(?:class|typename)\s*(?:\.\.\.)?\s*([A-Za-z_]\w*)', header)
                text = text[close + 1:].strip()
    for _ in range(8):
        stripped = text
        for qualifier in _DECLARATION_QUALIFIERS:
            prefix = qualifier + ' '
            if text.startswith(prefix):
                text = text[len(prefix):].strip()
        if text == stripped:
            break
    text = re.sub(r'\bDORIAX_API\b', '', text)
    return re.sub(r'\s+', ' ', text).strip(), names


def _signature_tail(text, i):
    """Whether a parameter list is followed by a declarator tail (const, noexcept, ; or {)."""
    n = len(text)
    while i < n:
        while i < n and text[i].isspace():
            i += 1
        if i >= n:
            return False
        if text[i] in ';{':
            return True
        if text[i] == '&':
            i += 2 if text.startswith('&&', i) else 1
            continue
        if text[i] == '=':
            i += 1
            continue
        if text[i] == '(':
            close = _match_paren(text, i)
            if close < 0:
                return False
            i = close + 1
            continue
        if text[i].isdigit():
            while i < n and (text[i].isdigit() or text[i] in 'uUlL'):
                i += 1
            continue
        word = re.match(r'[A-Za-z_]\w*', text[i:])
        if not word or word.group(0) not in _TAIL_WORDS:
            return False
        i += len(word.group(0))
    return False


def _return_acceptable(ret):
    """Whether ret is a clean C++ return type (including void)."""
    if not ret:
        return True
    if _simplify_return_type(ret):
        return True
    return bool(re.match(r'^(?:const\s+)?void\b', ret))


def _parse_method_signatures(public_body):
    """(name, params, return, template names) of each method declared in a class body."""
    found = []
    pos = 0
    while True:
        m = _METHOD_NAME.search(public_body, pos)
        if not m:
            break
        name = m.group(1)
        open_paren = m.end() - 1
        if name in _METHOD_KEYWORDS or (m.start() >= 2 and public_body[m.start() - 2:m.start()] == '::'):
            pos = open_paren + 1
            continue
        close = _match_paren(public_body, open_paren)
        if close < 0 or not _signature_tail(public_body, close + 1):
            pos = open_paren + 1
            continue
        start = max(public_body.rfind(c, 0, m.start()) for c in ';{}') + 1
        raw_ret = public_body[start:m.start()]
        if '[[deprecated' in raw_ret or raw_ret.rstrip().endswith('=') or re.search(r'\boperator\s*$', raw_ret):
            pos = close + 1
            continue
        ret, template_names = _strip_declaration_prefix(raw_ret)
        if not _parens_balanced(ret) or not _return_acceptable(ret):
            pos = open_paren + 1
            continue
        found.append((name, public_body[open_paren + 1:close].strip(), ret, template_names))
        pos = close + 1
    return found


def _overload_usable(cls, method, params, ret):
    """Whether a header overload uses no template type parameters (parameter packs stay)."""
    names = template_param_names.get((cls, method), set())
    for ident in re.findall(r'\b[A-Za-z_]\w*\b', params):
        if ident in names and not re.search(rf'\b{ident}\b(?:\s|&|\*)*\.\.\.', params):
            return False
    for ident in re.findall(r'\b[A-Za-z_]\w*\b', ret):
        if ident in names:
            return False
    return _return_acceptable(ret)


def _record_stack_comments(content):
    """Parameter lists from the comment above a function that reads the Lua stack."""
    block = re.compile(
        r'((?:^[ \t]*//[^\n]*\n){1,6})[ \t\n]*(?:static[ \t]+)?(?:int|void)\s+\w+\s*\(\s*lua_State',
        re.M,
    )
    for found in block.finditer(content):
        for sig in re.finditer(r'\b([A-Za-z_][A-Za-z0-9_]*)\s*\(([^)]*)\)', found.group(1)):
            params = sig.group(2).strip()
            listed = lua_stack_comments.setdefault(sig.group(1), [])
            if params not in listed:
                listed.append(params)


def _comment_args(text):
    """(name, optional) of a comment parameter list; brackets mark optional args."""
    args = []
    current = ''
    bracket = 0
    for c in text:
        if c == '[':
            if current.strip():
                args.append((current.strip(), False))
                current = ''
            bracket += 1
            continue
        if c == ']':
            if current.strip():
                args.append((current.strip(), True))
                current = ''
            bracket = max(0, bracket - 1)
            continue
        if c == ',':
            if current.strip():
                args.append((current.strip(), bracket > 0))
            current = ''
            continue
        current += c
    if current.strip():
        args.append((current.strip(), bracket > 0))
    return args


def _comment_params(text):
    """C++ parameter list built from names in a binding comment."""
    parts = []
    for name, optional in _comment_args(text):
        if name == '...' or name.endswith('...'):
            parts.append('...')
            continue
        if not re.match(r'^[A-Za-z_][A-Za-z0-9_]*$', name):
            continue
        default = ' = {}' if optional else ''
        parts.append(f'{_COMMENT_TYPES.get(name, "any")} {name}{default}')
    return ', '.join(parts)


def _record_nested_enum(class_lua, prop, body):
    """Record a static property whose lambda publishes one C++ enum as a Lua table."""
    found = re.findall(
        r'\.addVariable\(\s*"([^"]+)"\s*,\s*([A-Za-z_][A-Za-z0-9_:]*)::([A-Za-z_][A-Za-z0-9_]*)\s*\)',
        body,
    )
    qualifiers = {qualifier for _lua_name, qualifier, _member in found}
    if len(found) < 2 or len(qualifiers) != 1:
        return
    qualifier = next(iter(qualifiers))
    alias = f'{class_lua}_{prop}'
    # Values come from the headers, which are parsed after the bindings
    members = [(lua_name, cpp_name) for lua_name, _qualifier, cpp_name in found]
    nested_enum_alias[qualifier] = alias
    nested_enum_table[(class_lua, prop)] = (alias + 'Table', alias, members)


def parse_cpp_headers(base_dir):
    """Parse C++ headers to extract public method declarations with parameter info."""
    # class_methods[class_name] = { method_name: [(params_str, return_type), ...] }
    class_methods = {}
    # bool_members[class_name] = { member_name, ... }
    bool_members = {}
    bool_member = re.compile(r'(?<![A-Za-z0-9_])bool\s+([A-Za-z0-9_]+)\s*(?:=[^;(]*)?;')
    pointer_member = re.compile(r'(?<![A-Za-z0-9_:])[A-Za-z_][A-Za-z0-9_:<>]*\s*\*\s*([A-Za-z0-9_]+)\s*(?:=[^;{]*)?;')
    class_start = re.compile(
        r'(?:class|struct)\s+(?:[A-Z0-9_]+\s+)?([A-Za-z0-9_]+)\s*(?::[^{]+)?\{'
    )

    for root, dirs, files in os.walk(base_dir):
        for f in files:
            if not f.endswith('.h'):
                continue
            path = os.path.join(root, f)
            with open(path, 'r', encoding='utf-8', errors='ignore') as fh:
                text = fh.read()

            # Strip comments and preprocessor directives so they do not leak into return types
            text = re.sub(r'//.*', '', text)
            text = re.sub(r'/\*.*?\*/', '', text, flags=re.DOTALL)
            text = re.sub(r'^\s*#.*$', '', text, flags=re.M)

            relative = os.path.relpath(path, base_dir).replace(os.sep, '/')
            for em in RE_ENUM_START.finditer(text):
                type_headers.setdefault(em.group(1), relative)
                enum_values.setdefault(em.group(1), _enum_values(text[em.end():text.find('}', em.end())]))

            for cm in class_start.finditer(text):
                class_name = cm.group(1)
                type_headers.setdefault(class_name, relative)
                brace_pos = cm.end() - 1  # position of '{'
                body = _extract_class_body(text, brace_pos)
                if not body:
                    continue

                # A class can reopen 'public:' after a private block (Engine does)
                public_body = _public_declarations(body, cm.group(0).startswith('struct'))
                if not public_body.strip():
                    continue

                if class_name not in class_methods:
                    class_methods[class_name] = {}
                bool_members.setdefault(class_name, set()).update(bool_member.findall(public_body))
                pointer_members.setdefault(class_name, set()).update(pointer_member.findall(public_body))

                for name, cpp_type in _data_members(public_body):
                    member_types.setdefault(class_name, {}).setdefault(name, cpp_type)
                for m in RE_OPERATOR.finditer(public_body):
                    operand = _param_type(_simplify_params(m.group(3))) if m.group(3).strip() else ''
                    operator_returns.setdefault(class_name, {}).setdefault((m.group(2), operand), _simplify_return_type(m.group(1)))

                for method_name, params_raw, ret_type, template_names in _parse_method_signatures(public_body):
                    if method_name == class_name:
                        constructors.setdefault(class_name, []).append(_simplify_params(params_raw))
                    if method_name == class_name or method_name.startswith('~'):
                        continue
                    if (class_name, method_name) in EXCLUDED_HEADER_METHODS:
                        continue
                    if template_names:
                        template_param_names.setdefault((class_name, method_name), set()).update(template_names)
                        template_methods[(class_name, method_name)] = '<' + ', '.join(template_names) + '>'
                    params = _simplify_params(params_raw)
                    pointer_params[(class_name, method_name, params)] = ''.join(
                        str(i) for i, p in enumerate(_split_types_raw(params_raw)) if re.match(r'\s*(?:const\s+)?[A-Z]\w*\s*\*', p))
                    class_methods[class_name].setdefault(method_name, []).append((params, ret_type))

    return class_methods, bool_members

def _unique_symbols(symbols):
    """The first symbol of each (name, kind, parent), constructors by their signature."""
    seen = set()
    unique = []
    for s in symbols:
        key = (s.name, s.kind, s.parent, s.detail if s.kind == 'Constructor' else '')
        if key not in seen:
            seen.add(key)
            unique.append(s)
    return unique


def generate_header(symbols, output_path):
    """Generate engine_api_suggestions.h from parsed symbols."""
    unique = _unique_symbols([s for s in symbols if not s.deprecated])

    # Separate into categories for organized output
    enums = [s for s in unique if s.kind == 'Enum']
    enum_members = [s for s in unique if s.kind == 'EnumMember']
    classes = [s for s in unique if s.kind == 'Class']
    constructors = [s for s in unique if s.kind == 'Constructor']
    methods = [s for s in unique if s.kind == 'Method']
    cpp_methods_only = [s for s in unique if s.kind == 'CppMethod']
    static_methods = [s for s in unique if s.kind == 'StaticMethod']
    properties = [s for s in unique if s.kind == 'Property']
    constants = [s for s in unique if s.kind == 'Constant']
    events = [s for s in unique if s.kind == 'Event']

    def escape(s):
        return s.replace('\\', '\\\\').replace('"', '\\"')

    lines = []
    lines.append('// Auto-generated by generate_api_suggestions.py — DO NOT EDIT')
    lines.append('// Parsed from engine/core/script/binding/*.cpp')
    lines.append('#pragma once')
    lines.append('')
    lines.append('#include <string>')
    lines.append('#include <vector>')
    lines.append('#include <unordered_set>')
    lines.append('')
    lines.append('namespace doriax::editor {')
    lines.append('')

    # ── Engine type names (for syntax highlighting in both Lua and C++) ──
    lines.append('inline std::unordered_set<std::string> getEngineTypeNames() {')
    lines.append('    return {')
    class_names = sorted(set(s.name for s in classes))
    for name in class_names:
        lines.append(f'        "{escape(name)}",')
    lines.append('    };')
    lines.append('}')
    lines.append('')

    # ── Engine enum names ────────────────────────────────────────────────
    lines.append('inline std::unordered_set<std::string> getEngineEnumNames() {')
    lines.append('    return {')
    enum_names = sorted(set(s.name for s in enums))
    for name in enum_names:
        lines.append(f'        "{escape(name)}",')
    lines.append('    };')
    lines.append('}')
    lines.append('')

    # ── Engine builtin function names (static classes used as modules) ──
    lines.append('inline std::unordered_set<std::string> getEngineBuiltinNames() {')
    lines.append('    return {')
    # Classes that are used as static modules (all static functions, no constructor)
    static_classes = set()
    for s in static_methods:
        static_classes.add(s.parent)
    # Also add enum names as builtins for Lua namespace access
    all_builtins = sorted(static_classes | set(enum_names))
    for name in all_builtins:
        lines.append(f'        "{escape(name)}",')
    lines.append('    };')
    lines.append('}')
    lines.append('')

    # ── Full suggestion symbols ──────────────────────────────────────────
    lines.append('struct EngineAPISymbol {')
    lines.append('    const char* name;')
    lines.append('    const char* kind;   // maps to SuggestionKind')
    lines.append('    const char* detail;')
    lines.append('    const char* parent; // owning class/enum')
    lines.append('};')
    lines.append('')
    # ── Static properties, as "Class.name" ───────────────────────────────
    lines.append('inline std::unordered_set<std::string> getEngineStaticProperties() {')
    lines.append('    return {')
    for name in sorted(set(f'{s.parent}.{s.name}' for s in unique if s.shared and s.kind == 'Property')):
        lines.append(f'        "{escape(name)}",')
    lines.append('    };')
    lines.append('}')
    lines.append('')

    # ── Properties Lua can only read, as "Class.name" ────────────────────
    lines.append('inline std::unordered_set<std::string> getEngineReadOnlyProperties() {')
    lines.append('    return {')
    for name in sorted(set(f'{s.parent}.{s.name}' for s in unique if s.readonly)):
        lines.append(f'        "{escape(name)}",')
    lines.append('    };')
    lines.append('}')
    lines.append('')

    # ── Properties that hold true or false, as "Class.name" ──────────────
    lines.append('inline std::unordered_set<std::string> getEngineBoolProperties() {')
    lines.append('    return {')
    for name in sorted(set(f'{s.parent}.{s.name}' for s in unique if s.boolean)):
        lines.append(f'        "{escape(name)}",')
    lines.append('    };')
    lines.append('}')
    lines.append('')

    # ── Events scripts register for, as "Class.name" ─────────────────────
    lines.append('inline std::unordered_set<std::string> getEngineEventProperties() {')
    lines.append('    return {')
    for name in sorted(set(f'{s.parent}.{s.name}' for s in events)):
        lines.append(f'        "{escape(name)}",')
    lines.append('    };')
    lines.append('}')
    lines.append('')

    # ── The bound symbols in C++, by "call/", "prop/" or "enum/" ──────────
    lines.append('struct EngineCppSymbol {')
    lines.append('    const char* key;')
    lines.append('    const char* read;   // a member, a call or a value')
    lines.append('    const char* write;  // a setter, or = for a data member')
    lines.append('    const char* result; // * for a pointer, & for a reference it can change')
    lines.append('    const char* pointers; // the parameters, by number, that point to a class')
    lines.append('};')
    lines.append('')
    lines.append('inline const std::vector<EngineCppSymbol>& getEngineCppSymbols() {')
    lines.append('    static const std::vector<EngineCppSymbol> symbols = {')
    cpp_groups = {'Method': 'call', 'StaticMethod': 'call', 'Property': 'prop', 'Constant': 'prop', 'EnumMember': 'enum'}
    cpp_seen = set()
    for s in unique:
        group = cpp_groups.get(s.kind)
        if not group or not s.cpp_read or not s.parent:
            continue
        key = f'{group}/{s.parent}.{s.name}'
        if key in cpp_seen:
            continue
        cpp_seen.add(key)
        lines.append(f'        {{"{escape(key)}", "{escape(s.cpp_read)}", "{escape(s.cpp_write)}", "{s.cpp_result}", "{s.cpp_pointers}"}},')
    lines.append('    };')
    lines.append('    return symbols;')
    lines.append('}')
    lines.append('')

    # ── The header of each bound class and enum, from the engine core ────
    lines.append('struct EngineTypeHeader {')
    lines.append('    const char* name;')
    lines.append('    const char* header;')
    lines.append('};')
    lines.append('')
    lines.append('inline const std::vector<EngineTypeHeader>& getEngineTypeHeaders() {')
    lines.append('    static const std::vector<EngineTypeHeader> headers = {')
    listed = {}
    for name in class_names:
        if name in type_headers:
            listed[name] = type_headers[name]
    for s in enum_members:
        # LightType::POINT, or Plane::Side::BOTH of a class
        owner = s.cpp_read.split('::')[0]
        if s.parent not in listed and owner in type_headers:
            listed[s.parent] = type_headers[owner]
    for name in sorted(listed):
        lines.append(f'        {{"{escape(name)}", "{escape(listed[name])}"}},')
    lines.append('    };')
    lines.append('    return headers;')
    lines.append('}')
    lines.append('')

    lines.append('inline const std::vector<EngineAPISymbol>& getEngineAPISymbols() {')
    lines.append('    static const std::vector<EngineAPISymbol> symbols = {')

    all_symbols = enums + enum_members + classes + constructors + methods + static_methods + \
                  properties + constants + events + cpp_methods_only
    for s in all_symbols:
        sk = 'LuaMethod' if s.lua_only else kind_to_suggestion_kind(s.kind)
        lines.append(
            f'        {{"{escape(s.name)}", "{sk}", '
            f'"{escape(s.detail)}", "{escape(s.parent)}"}},')

    lines.append('    };')
    lines.append('    return symbols;')
    lines.append('}')
    lines.append('')

    # Extra Lua overloads for the code editor, kept out of getEngineAPISymbols()
    lines.append('inline const std::vector<EngineAPISymbol>& getEngineLuaOverloads() {')
    lines.append('    static const std::vector<EngineAPISymbol> symbols = {')
    for s in methods + static_methods:
        sk = 'LuaMethod' if s.lua_only else kind_to_suggestion_kind(s.kind)
        for detail in s.extra_details:
            lines.append(
                f'        {{"{escape(s.name)}", "{sk}", '
                f'"{escape(detail)}", "{escape(s.parent)}"}},')
    lines.append('    };')
    lines.append('    return symbols;')
    lines.append('}')
    lines.append('')
    lines.append('} // namespace doriax::editor')
    lines.append('')

    os.makedirs(os.path.dirname(output_path), exist_ok=True)
    with open(output_path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines))

    print(f'[generate_api_suggestions] Generated {output_path}')
    print(f'  Classes: {len(classes)}, Methods: {len(methods)}, '
          f'CppMethods: {len(cpp_methods_only)}, '
          f'StaticMethods: {len(static_methods)}, Properties: {len(properties)}, '
          f'Constants: {len(constants)}, Events: {len(events)}, '
          f'Enums: {len(enums)}, EnumMembers: {len(enum_members)}')


# ── Lua stubs for lua-language-server ─────────────────────────────────────

LUA_INTEGERS = {
    'int', 'unsigned', 'unsigned int', 'long', 'unsigned long', 'long long', 'unsigned long long',
    'short', 'unsigned short', 'unsigned char', 'size_t', 'Entity',
    'int8_t', 'int16_t', 'int32_t', 'int64_t', 'uint8_t', 'uint16_t', 'uint32_t', 'uint64_t',
}
LUA_KEYWORDS = {
    'and', 'break', 'do', 'else', 'elseif', 'end', 'false', 'for', 'function', 'global', 'goto', 'if',
    'in', 'local', 'nil', 'not', 'or', 'repeat', 'return', 'then', 'true', 'until', 'while',
}
RE_CALLBACK = re.compile(r'^(?:FunctionSubscribe|function)\s*<(.*)>$')
# Lua classes of the events, which the class parser leaves out
RE_EVENT_CLASS = re.compile(r'\.beginClass\s*<\s*FunctionSubscribe\s*<(.*?)>\s*>\s*\(\s*"([^"]+)"\s*\)')


def _callback_signature(signature, names):
    """LuaLS (name, type) parameters and return type of a C++ signature like void(int, float)."""
    m = re.match(r'^(.*?)\s*\((.*)\)$', signature.strip())
    params = [p for p in _split_types_raw(m.group(2)) if p.strip() not in ('', 'void')]
    return [(f'a{i + 1}', _lua_type(p, names) or 'any') for i, p in enumerate(params)], _lua_type(m.group(1), names)


def _fun_type(params, returns):
    return 'fun(' + ', '.join(f'{p}: {t}' for p, t in params) + ')' + (f': {returns}' if returns else '')


def _bare_type(cpp):
    """A C++ type without namespaces, qualifiers, references and pointers."""
    t = re.sub(r'\b(?:std|doriax)::', '', cpp)
    t = re.sub(r'\b(?:const|volatile|virtual|static|inline|constexpr|struct|class|typename)\b', ' ', t)
    return re.sub(r'\s+', ' ', re.sub(r'[&*]', ' ', t)).strip()


def _type_key(cpp):
    """A C++ type as the names of the stubs are keyed."""
    return _bare_type(cpp).replace(' ', '')


def _lua_type(cpp, names, owner=''):
    """LuaLS type of a C++ type, '' for void, 'any' when Lua gets nothing known."""
    # void* is a Lua value with no declared class; bare void would drop the return
    if re.search(r'\bvoid\s*\*', cpp):
        return 'any'
    pointer_to_char = re.search(r'\bchar\s*\*', cpp)
    t = _bare_type(cpp)
    # a character is a string in Lua
    if pointer_to_char or t in ('string', 'wstring', 'char', 'wchar_t'):
        return 'string'
    if t in ('', 'void'):
        return ''
    if t == 'function':
        return 'function'
    qualified = f'{owner}::{t}' if owner and '::' not in t else t
    if qualified in nested_enum_alias:
        return nested_enum_alias[qualified]
    if t in nested_enum_alias:
        return nested_enum_alias[t]
    if t == 'bool':
        return 'boolean'
    if t in ('float', 'double'):
        return 'number'
    if t in LUA_INTEGERS:
        return 'integer'
    # an event Lua has a class of
    if _type_key(t) in names:
        return names[_type_key(t)]
    m = RE_CALLBACK.match(t)
    if m:
        return _fun_type(*_callback_signature(m.group(1), names))
    m = re.match(r'^(?:vector|array|list|deque|set|unordered_set)\s*<(.*)>$', t)
    if m:
        return (_lua_type(_split_types_raw(m.group(1))[0], names, owner) or 'any') + '[]'
    m = re.match(r'^(?:map|unordered_map|NothrowMap)\s*<(.*)>$', t)
    if m:
        key, value = (_split_types_raw(m.group(1)) + ['', ''])[:2]
        return f'table<{_lua_type(key, names) or "any"}, {_lua_type(value, names) or "any"}>'
    return names.get(t) or names.get(t.split('::')[-1]) or 'any'


def _optional_type(cpp_type):
    """(inner type, True) when cpp_type is std::optional<T>."""
    found = re.search(r'\boptional\s*<', cpp_type)
    if not found:
        return cpp_type, False
    close = _matching_angle(cpp_type, found.end() - 1)
    if close < 0 or cpp_type[close + 1:].strip():
        return cpp_type, False
    return cpp_type[found.end():close].strip(), True


def _lua_default_optional(cpp_type, default):
    """Whether a C++ default value can actually be omitted in Lua."""
    d = default.strip()
    if not d:
        return False
    # '{}' marks std::optional/comment optionals; LuaBridge also accepts omitted bool=false or null
    if d in ('{}', 'nullptr', 'NULL'):
        return True
    return _bare_type(cpp_type) == 'bool' and d == 'false'


def _lua_params(params, names, owner=''):
    """(name, type, optional) of a simplified C++ parameter list."""
    result = []
    for i, param in enumerate(p for p in _split_types_raw(params) if p.strip()):
        declaration, _, default = param.partition('=')
        parts = declaration.strip().rsplit(' ', 1)
        cpp_type, name = (parts[0], parts[1]) if len(parts) == 2 else (parts[0], '')
        # the method reads its arguments from the Lua stack
        if 'lua_State' in cpp_type or cpp_type.endswith('...'):
            result.append(('...', 'any', False))
            continue
        cpp_type, optional = _optional_type(cpp_type)
        if not re.match(r'^[A-Za-z_][A-Za-z0-9_]*$', name):
            name = f'p{i + 1}'
        if name in LUA_KEYWORDS:
            name += '_'
        is_opt = optional or _lua_default_optional(cpp_type, default)
        result.append((name, _lua_type(cpp_type, names, owner) or 'any', is_opt))
    return result


def _lua_comment(text):
    return [f'---{line}' for line in text.split('\n')] if text else []


def _lua_function(owner, sep, name, params, returns, doc, names, deprecated=False, owner_cpp=''):
    lines = _lua_comment(doc) + (['---@deprecated'] if deprecated else [])
    lua_params = _lua_params(params, names, owner_cpp or owner)
    for param, lua_type, optional in lua_params:
        lines.append(f'---@param {param}{"?" if optional else ""} {lua_type}')
    lua_return = _lua_type(returns, names, owner_cpp or owner)
    if lua_return:
        lines.append(f'---@return {lua_return}')
    lines.append(f'function {owner}{sep}{name}({", ".join(p[0] for p in lua_params)}) end')
    return lines


def _member_type(accessor, cpp_methods, mutator='', shared=False):
    """C++ type a property reads through its accessor, '' when unknown."""
    m = re.search(r'constantCopy<\s*([A-Za-z0-9_:]+)', accessor)
    if m:
        return m.group(1)
    m = RE_LAMBDA_SIGNATURE.search(accessor)
    if m:
        return m.group(2)
    ret = _getter_return_type(accessor, cpp_methods)
    if ret:
        return ret
    m = re.search(r'&\s*([A-Za-z0-9_]+)::([A-Za-z0-9_]+)', accessor)
    if not m:
        # a lambda returning &self->onPress
        m = re.search(r'^\[\]\s*\(\s*(?:const\s+)?([A-Za-z0-9_]+)\s*[*&].*?return\s*&?\s*self->([A-Za-z0-9_]+)\s*;', accessor)
    if m:
        found = member_types.get(m.group(1), {}).get(m.group(2), '')
        if found:
            return found
        # Fall back to a zero-arg getter overload, e.g. constOverload<>(&Text::getFont)
        overloads = cpp_methods.get(m.group(1), {}).get(m.group(2), [])
        ret = next((r for params, r in overloads if not params), '')
        if ret:
            return ret
    # Fall back to the value parameter type of a setter lambda
    if mutator:
        parsed = _parse_lambda_argument(mutator, not shared)
        if parsed:
            setter_types = _param_types(parsed[0])
            if len(setter_types) == 1:
                return setter_types[0]
    return ''


LUA_PRELUDE = [
    '---@meta doriax',
    '-- Doriax engine API for lua-language-server, generated from the engine bindings.',
    '',
    '---A Lua script attached to an entity, as self in its methods',
    '---@class LuaScript',
    '---@field scene Scene',
    '---@field entity integer',
    '',
    '---Calls self:methodName on an engine event, such as "onUpdate"',
    '---@param script LuaScript',
    '---@param methodName string',
    '---@param tag? string',
    'function RegisterEngineEvent(script, methodName, tag) end',
    '',
    '---Calls self:methodName when a component event fires, such as a button\'s onClick',
    '---@param script LuaScript',
    '---@param event any',
    '---@param methodName string',
    '---@param tag? string',
    'function RegisterEvent(script, event, methodName, tag) end',
    '',
]


def _lua_enum(name, members, docs):
    lines = _lua_comment(docs.get(name, {}).get('description', ''))
    lines.append(f'---@enum {name}')
    lines.append(f'{name} = {{')
    for i, member in enumerate(members):
        owner, _, value_name = member.cpp_read.rpartition('::')
        value = enum_values.get(owner.split('::')[-1], {}).get(value_name)
        lines.append(f'    {member.name} = {value if value is not None else i},')
    return lines + ['}', '']


def _lua_event(name, signature, names):
    """An engine event: called as a function, and add subscribes one more."""
    params, returns = _callback_signature(signature, names)
    lines = [
        f'---@class {name}',
        f'---@overload {_fun_type(params, returns)}',
        f'{name} = {{}}',
        '',
        '---Calls func each time the event is called, under a tag',
        '---@param tag string',
        f'---@param func {_fun_type(params, returns)}',
        '---@return boolean',
        f'function {name}:add(tag, func) end',
        '',
        '---Calls every function added',
    ]
    lines += [f'---@param {p} {t}' for p, t in params]
    if returns:
        lines.append(f'---@return {returns}')
    lines.append(f'function {name}:call({", ".join(p for p, _ in params)}) end')
    return lines + ['']


def _lua_class(name, cls, members, doc, names, cpp_methods, callbacks, types):
    """A class with its operators, fields and constructors, and its table."""
    member_docs = doc.get('members', {})
    lines = _lua_comment(doc.get('description', ''))
    if doc.get('url'):
        lines.append(f'---[Doriax reference]({doc["url"]})')
    base = names.get(_type_key(cls.base), '') if cls.base else ''
    lines.append(f'---@class {name}' + (f': {base}' if base else ''))

    for s in members:
        if s.kind != 'Operator':
            continue
        op = LUA_OPERATORS[s.name]
        if op == 'unm':
            lines.append(f'---@operator unm: {name}')
            continue
        symbol = {'add': '+', 'sub': '-', 'mul': '*', 'div': '/'}[op]
        for overload in s.overloads:
            operand = overload[0] if overload else ''
            result = operator_returns.get(cls.cpp_class, {}).get((symbol, operand)) or name
            lines.append(f'---@operator {op}({_lua_type(operand, names) or "any"}): {_lua_type(result, names) or name}')

    old = []  # a ---@field cannot be deprecated, a table field can
    for s in members:
        if s.kind not in ('Property', 'Constant', 'Event') or s.name in LUA_KEYWORDS:
            continue
        nested = nested_enum_table.get((name, s.name))
        lua_type = nested[0] if nested else (_lua_type(_member_type(s.accessor, cpp_methods, s.mutator, s.shared), names, cls.cpp_class or name) or 'any')
        # an event also takes a function, as btn.onPress = function() end
        if lua_type in callbacks and 'lua_State' in s.mutator:
            lua_type += '|' + callbacks[lua_type]
        types.append(lua_type)
        notes = member_docs.get(s.name, '')
        if s.readonly or s.kind == 'Constant':
            notes = ('Read-only. ' + notes).strip()
        elif s.detail.endswith('(copy)'):
            notes = ('A copy: set the whole value to change it. ' + notes).strip()
        if s.deprecated:
            old += _lua_comment(notes) + ['---@deprecated', f'---@type {lua_type}', f'{name}.{s.name} = nil', '']
            continue
        lines.append(f'---@field {s.name} {lua_type}' + (f' {notes}' if notes else ''))

    for s in members:
        if s.kind != 'Constructor':
            continue
        params = s.detail[s.detail.find('(') + 1:-1]
        def _stem(cpp):
            return _param_type(cpp).split('::')[-1]
        bound = [_stem(p) for p in _split_types(params)]
        header = next((c for c in constructors.get(cls.cpp_class or name, [])
                       if [_stem(p) for p in _split_types(c)] == bound), params)
        lua_params = ', '.join(f'{p}{"?" if o else ""}: {t}' for p, t, o in _lua_params(header, names, cls.cpp_class or name))
        lines.append(f'---@overload fun({lua_params}): {name}')
    return lines + [f'{name} = {{}}', ''] + old


def _lua_nested_enums():
    """Alias and table class for each enum published as Class.Property."""
    lines = []
    for (_cls, _prop), (table, alias, members) in sorted(nested_enum_table.items()):
        lines.append(f'---@alias {alias} integer')
        lines.append(f'---@class {table}')
        for lua_name, _cpp_name in members:
            lines.append(f'---@field {lua_name} {alias}')
        lines.append(f'{table} = {{}}')
        lines.append('')
    return lines


def _lua_methods(name, members, doc, names, cpp_methods, types, owner_cpp=''):
    """A definition of each method, and one more of each other overload Lua gets."""
    member_docs = doc.get('members', {})
    lines = []
    for s in members:
        if s.kind not in ('Method', 'StaticMethod'):
            continue
        sep = '.' if s.kind == 'StaticMethod' else ':'
        signatures = list(s.lua_overloads)
        if s.lua_signature and s.lua_signature in signatures:
            signatures.remove(s.lua_signature)
            signatures.insert(0, s.lua_signature)
        if not signatures:
            signatures = [s.lua_signature or ('...', '')]
        seen = set()
        first = True
        for params, returns in signatures:
            if params in seen:
                continue
            seen.add(params)
            doc_text = member_docs.get(s.name, '') if first else ''
            first = False
            if params == '...':
                types.append('any')
                lines += _lua_comment(doc_text) + (['---@deprecated'] if s.deprecated else [])
                lines.append('---@param ... any')
                lines.append(f'function {name}{sep}{s.name}(...) end')
            else:
                types.append(_lua_type(returns, names, owner_cpp) or 'void')
                lines += _lua_function(name, sep, s.name, params, returns, doc_text, names, s.deprecated, owner_cpp)
        lines.append('')
    return lines


def generate_lua_stubs(symbols, events, cpp_methods, docs, output_path):
    """Write a lua-language-server definition file of the bound API and its events."""
    symbols = _unique_symbols(symbols)
    classes = {s.name: s for s in symbols if s.kind == 'Class'}
    enums = {}
    members = {}
    for s in symbols:
        if s.kind == 'EnumMember' and s.parent not in classes:
            enums.setdefault(s.parent, []).append(s)
        elif s.parent in classes and s.kind not in ('Class', 'CppMethod', 'EnumMember'):
            members.setdefault(s.parent, []).append(s)
    names = {name: name for name in classes}
    names['LuaScript'] = 'LuaScript'
    names.update({cls.cpp_class: name for name, cls in classes.items() if cls.cpp_class})
    names.update(nested_enum_alias)
    names.update({name: name for name in enums})
    names.update({_type_key(f'FunctionSubscribe<{signature}>'): name for signature, name in events.items()})
    callbacks = {name: _fun_type(*_callback_signature(signature, names)) for signature, name in events.items()}

    types = []  # every type written, to tell how many are known
    lines = list(LUA_PRELUDE)
    lines += _lua_nested_enums()
    for name in sorted(enums):
        lines += _lua_enum(name, enums[name], docs)
    for signature, name in sorted(events.items(), key=lambda item: item[1]):
        lines += _lua_event(name, signature, names)
    for name in sorted(classes):
        doc = docs.get(name, {})
        own = members.get(name, [])
        # an event it derives from has add and call, with their types
        if names.get(_type_key(classes[name].base)) in callbacks:
            own = [s for s in own if s.name not in ('add', 'call')]
        lines += _lua_class(name, classes[name], own, doc, names, cpp_methods, callbacks, types)
        lines += _lua_methods(name, own, doc, names, cpp_methods, types, classes[name].cpp_class or name)

    os.makedirs(os.path.dirname(output_path), exist_ok=True)
    with open(output_path, 'w', encoding='utf-8') as f:
        f.write('\n'.join(lines))
    print(f'[generate_api_suggestions] Generated {output_path} ({len(types) - types.count("any")} typed, {types.count("any")} any)')


# ── Doc comments in the engine headers copied next to the editor ──────────

RE_CLASS_LINE = re.compile(r'^\s*(?:class|struct)\s+(?:DORIAX_API\s+)?([A-Za-z0-9_]+)\b')
RE_MEMBER_LINE = re.compile(r'^\s*(?:(?:virtual|static|inline|explicit|constexpr)\s+)*[A-Za-z_][\w:<>,\s*&]*?\b([A-Za-z_]\w*)\s*[(=;]')


def _doc_lines(indent, text):
    return [f'{indent}/// {line}' for line in textwrap.wrap(text, 96)]


def _annotate_header(text, class_docs):
    """The header with /// comments above each documented class and member."""
    out = []
    depth = 0
    stack = []  # (class, depth of its body)
    pending = None
    for line in text.split('\n'):
        code = re.sub(r'//.*', '', line)
        indent = line[:len(line) - len(line.lstrip())]
        # a template line comes after the comments
        at = len(out) - 1 if out and out[-1].strip().startswith('template') else len(out)
        # never inside a macro continued over lines
        documented = (at > 0 and out[at - 1].strip().startswith('///')) or (out and out[-1].rstrip().endswith('\\'))
        m = RE_CLASS_LINE.match(code)
        current = stack[-1][0] if stack and stack[-1][1] == depth else None
        if m and m.group(1) in class_docs and not code.rstrip().endswith(';'):
            pending = m.group(1)
            description, url, _ = class_docs[pending]
            if not documented and (description or url):
                out[at:at] = _doc_lines(indent, description) + ([f'{indent}/// {url}'] if url else [])
        elif current and not documented:
            m = RE_MEMBER_LINE.match(code)
            if m and m.group(1) in class_docs[current][2]:
                out[at:at] = _doc_lines(indent, class_docs[current][2][m.group(1)])
        out.append(line)
        for c in code:
            if c == '{':
                depth += 1
                if pending:
                    stack.append((pending, depth))
                    pending = None
            elif c == '}':
                if stack and stack[-1][1] == depth:
                    stack.pop()
                depth -= 1
        if code.rstrip().endswith(';'):
            pending = None
    return '\n'.join(out)


def annotate_headers(symbols, cpp_methods, docs, engine_core_dir, overlay_dir):
    """Write documented copies of the engine headers under overlay_dir."""
    classes = {s.name: s for s in symbols if s.kind == 'Class'}
    # C++ class -> (description, url, {member: text})
    class_docs = {}
    def add(cpp_class, member, text):
        class_docs.setdefault(cpp_class, ('', '', {}))[2].setdefault(member, text)

    for name, doc in docs.items():
        cpp_class = classes[name].cpp_class if name in classes else name
        class_docs[cpp_class] = (doc.get('description', ''), doc.get('url', ''), {})
        for member, text in doc.get('members', {}).items():
            if member in cpp_methods.get(cpp_class, {}) or member in member_types.get(cpp_class, {}):
                add(cpp_class, member, text)

    # a Lua name documents the C++ members it is bound to
    for s in symbols:
        text = docs.get(s.parent, {}).get('members', {}).get(s.name)
        if not text or s.parent not in classes:
            continue
        if s.kind in ('Method', 'StaticMethod') and s.callee:
            add(s.callee[0], s.callee[1].split('<')[0], text)
        elif s.kind in ('Property', 'Constant', 'Event'):
            for owner, member in re.findall(r'&\s*([A-Za-z0-9_]+)::([A-Za-z0-9_]+)', s.accessor + ' ' + s.mutator):
                add(owner, member, text)

    headers = {}
    for cpp_class in class_docs:
        if cpp_class in type_headers:
            headers.setdefault(type_headers[cpp_class], []).append(cpp_class)

    root = os.path.basename(os.path.normpath(engine_core_dir))
    for relative in sorted(headers):
        with open(os.path.join(engine_core_dir, relative), encoding='utf-8') as f:
            text = f.read()
        annotated = _annotate_header(text, class_docs)
        if annotated != text:
            path = os.path.join(overlay_dir, root, relative)
            os.makedirs(os.path.dirname(path), exist_ok=True)
            with open(path, 'w', encoding='utf-8', newline='') as f:
                f.write(annotated)
    print(f'[generate_api_suggestions] Documented {len(headers)} engine headers')


def parse_event_classes(binding_files):
    """Lua class of each FunctionSubscribe signature bound."""
    events = {}
    for filepath in binding_files:
        with open(filepath, encoding='utf-8') as f:
            for signature, name in RE_EVENT_CLASS.findall(f.read()):
                events.setdefault(signature.strip(), name)
    return events


def main():
    if len(sys.argv) < 3:
        print(f'Usage: {sys.argv[0]} <binding_dir> <output_header>')
        sys.exit(1)

    if len(sys.argv) < 3:
        print(f'Usage: {sys.argv[0]} <binding_dir> <output_header> [engine_core_dir]')
        sys.exit(1)

    binding_dir = sys.argv[1]
    output_path = sys.argv[2]
    engine_core_dir = sys.argv[3] if len(sys.argv) > 3 else os.path.abspath(os.path.join(binding_dir, '..', '..'))
    # Lua stubs and documented headers, with the docs they take
    overlay_dir = sys.argv[4] if len(sys.argv) > 4 else ''
    docs_path = sys.argv[5] if len(sys.argv) > 5 else ''

    binding_files = sorted(glob.glob(os.path.join(binding_dir, '*.cpp')))
    if not binding_files:
        print(f'WARNING: No binding files found in {binding_dir}')
        sys.exit(1)

    all_symbols = []
    for filepath in binding_files:
        syms = parse_binding_file(filepath)
        all_symbols.extend(syms)
        print(f'  Parsed {os.path.basename(filepath)}: {len(syms)} symbols')

    cpp_methods, bool_members = parse_cpp_headers(engine_core_dir)

    def _format_detail(parent, name, sep, overload):
        """Build a 'Parent<sep>name(params) -> Return' detail from a (params, return) pair."""
        params, ret_type = overload
        detail = f'{parent}{sep}{name}({params})'
        returns = _simplify_return_type(ret_type)
        # LogicNodes locates the parameter list with rfind(')'), so omit returns with parens
        if returns and '(' not in returns:
            detail += f' -> {returns}'
        return detail

    # Shortest overloads per method: all for logic graphs, non-template for Lua
    cpp_signatures = {}
    lua_cpp_signatures = {}
    for cls, methods_dict in cpp_methods.items():
        for method_name, overloads in methods_dict.items():
            # Pick the shortest overload as primary detail (most common / simplest)
            shortest = min(overloads, key=lambda o: len(o[0])) if overloads else ('', '')
            cpp_signatures[(cls, method_name)] = shortest
            usable = [o for o in overloads if _overload_usable(cls, method_name, o[0], o[1])]
            if usable:
                lua_cpp_signatures[(cls, method_name)] = min(usable, key=lambda o: len(o[0]))

    # Update existing LuaBridge method symbols with param + return info from C++ headers
    for s in all_symbols:
        if s.kind in ('Method', 'StaticMethod') and s.parent:
            sep = '.' if s.kind == 'StaticMethod' else ':'
            # Keep the primary row stable for logic graph node lookup
            primary_sig = s.signature or cpp_signatures.get((s.parent, s.name)) or cpp_signatures.get((s.parent, s.getter))
            if s.signature is None and s.bound is not None:
                primary_sig = _bound_overload(cpp_methods.get(s.parent, {}).get(s.name, []), s.bound)
            if primary_sig is not None and not s.callee and not s.lambdas and 'function<' in primary_sig[0]:
                primary_sig = None
            if primary_sig is not None:
                s.detail = _format_detail(s.parent, s.name, sep, primary_sig)

            # Resolve all Lua-callable overloads for Lua stubs and code editor parameter hints
            template = re.match(r'^get[A-Za-z]*<([A-Za-z0-9_:]+)>$', s.callee[1]) if s.callee else None
            if s.lambdas:
                s.lua_overloads = _resolve_lambdas(s, cpp_methods)
                lua_sig = s.lua_overloads[0]
            elif template:
                lua_sig = ('', template.group(1))
                s.lua_overloads = [lua_sig]
            elif s.overloads:
                header = _header_overloads(s, cpp_methods)
                fallback = header[0][1] if header else ''
                s.lua_overloads = []
                for types in s.overloads:
                    params, ret = _bound_overload(header, types)
                    s.lua_overloads.append((params, ret or fallback))
                lua_sig = s.signature or lua_cpp_signatures.get((s.parent, s.name)) or lua_cpp_signatures.get((s.parent, s.getter))
                if s.signature is None and s.bound is not None:
                    lua_sig = _bound_overload(header, s.bound)
                    if lua_sig[1] == '' and fallback:
                        lua_sig = (lua_sig[0], fallback)
            else:
                lua_sig = s.signature
                if lua_sig is None and s.bound is not None:
                    lua_sig = _bound_overload(_header_overloads(s, cpp_methods), s.bound)
                if lua_sig is None and s.getter:
                    lua_sig = lua_cpp_signatures.get((s.parent, s.getter))
                if lua_sig is None and s.callee:
                    lua_sig = lua_cpp_signatures.get(s.callee) or lua_cpp_signatures.get((s.parent, s.name))
                if lua_sig is None:
                    # Skip C++ overloads taking std::function factories when Lua reads the stack instead
                    header = lua_cpp_signatures.get((s.parent, s.name))
                    if header and 'function<' not in header[0]:
                        lua_sig = header
                commented = lua_stack_comments.get(s.name) if lua_sig is None and not s.callee and not s.lambdas else None
                if commented:
                    s.lua_overloads = [(_comment_params(text), '') for text in commented]
                    lua_sig = s.lua_overloads[0]
                else:
                    s.lua_overloads = [lua_sig] if lua_sig is not None else [('...', '')]
            s.lua_signature = lua_sig

            # Keep only distinct additional overloads for code editor parameter hints
            seen_types = {tuple(_param_types(primary_sig[0]))} if primary_sig is not None else {()}
            for params, ret in s.lua_overloads:
                if params == '...':
                    continue
                sig_types = tuple(_param_types(params))
                if sig_types in seen_types:
                    continue
                seen_types.add(sig_types)
                clean_params = re.sub(r'\s*=\s*\{\}', '', params)
                s.extra_details.append(_format_detail(s.parent, s.name, sep, (clean_params, ret)))

    lua_classes = {s.name for s in all_symbols if s.kind == 'Class'}

    for s in all_symbols:
        if s.kind == 'Property' and s.accessor:
            s.boolean = _is_bool_property(s.accessor, cpp_methods, bool_members)

    method_names = {name for methods_dict in cpp_methods.values() for name in methods_dict}
    for s in all_symbols:
        if s.kind in ('Property', 'Constant') and s.accessor:
            s.cpp_read, s.cpp_write = _cpp_property(s, cpp_methods, method_names, bool_members)

    # a logic graph reaches a pointer's members with -> and keeps a reference as one
    for s in all_symbols:
        if s.kind in ('Method', 'StaticMethod') and s.callee:
            params, returns = _callee_overload(s, cpp_methods)
            s.cpp_result = _result_kind(returns)
            s.cpp_pointers = pointer_params.get((*s.callee, params), '')
        elif s.kind in ('Property', 'Constant') and s.cpp_read:
            member = _member_pointer(s.accessor)
            if member and member[1] in pointer_members.get(member[0], set()):
                s.cpp_result = '*'
            else:
                s.cpp_result = _result_kind(_getter_return_type(s.accessor, cpp_methods))

    # Tag properties whose getter gives Lua a copy (obj.position.y = 1 changes nothing)
    for s in all_symbols:
        if s.kind == 'Property' and s.getter:
            copied = _copied_type(_getter_return_type(s.getter, cpp_methods), lua_classes)
            if copied:
                s.detail += f' -> {copied} (copy)'

    # C++ methods a bound class does NOT expose to Lua: 'CppMethod' + Class::method,
    # so nothing offers them as Lua calls that would resolve to nil.
    lua_bound_methods = {
        (s.name, s.parent): s for s in all_symbols
        if s.kind in ('Method', 'StaticMethod')
    }
    cpp_symbols = []
    for cls in lua_classes:
        methods_dict = cpp_methods.get(cls, {})
        for method_name, overloads in methods_dict.items():
            bound = lua_bound_methods.get((method_name, cls))
            # a lambda with parameters no C++ overload has is the Lua form alone
            if bound and bound.kind == 'Method' and bound.signature and \
                    _param_types(bound.signature[0]) not in [_param_types(o[0]) for o in overloads]:
                bound.lua_only = True
            elif bound:
                continue
            shortest = min(overloads, key=lambda o: len(o[0])) if overloads else ('', '')
            cpp_symbols.append(APISymbol(
                method_name, 'CppMethod',
                _format_detail(cls, method_name + template_methods.get((cls, method_name), ''), '::', shortest), cls
            ))
    all_symbols.extend(cpp_symbols)

    generate_header(all_symbols, output_path)

    if overlay_dir:
        docs = {}
        if docs_path and os.path.exists(docs_path):
            with open(docs_path, encoding='utf-8') as f:
                docs = json.load(f)
        shutil.rmtree(overlay_dir, ignore_errors=True)
        generate_lua_stubs(all_symbols, parse_event_classes(binding_files), cpp_methods, docs,
                           os.path.join(overlay_dir, 'lua-api', 'doriax.lua'))
        annotate_headers(all_symbols, cpp_methods, docs, engine_core_dir, overlay_dir)


if __name__ == '__main__':
    main()
