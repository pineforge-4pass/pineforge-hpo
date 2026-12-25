"""Bind documented release pins and producer versions to the committed gitlinks.

Engine and codegen share one version. HPO's version has the same first two numbers and is
not below it, so a fix of HPO alone can be released without a new engine and codegen.

The light CI job checks repository files and gitlinks without the producers.
The Python CI job also initializes both submodules and installs pineforge-codegen.
Controls change in-memory inputs to the same checks used for the live checkout.
"""

from dataclasses import dataclass, replace
from importlib import metadata
from pathlib import Path
import re
import subprocess
import tomllib
import unittest


ROOT = Path(__file__).resolve().parents[2]
ENGINE = "external/pineforge-engine"
CODEGEN = "external/pineforge-codegen-oss"
README_PIN = re.compile(
    r"^The gitlinks pin the releases this HPO revision targets:\s*"
    r"engine\s+(?P<engine_tag>\S+)\s+\(`(?P<engine_sha>[0-9a-f]{7,40})`,\s*"
    r"C ABI [0-9]+\)\s+and codegen\s+(?P<codegen_tag>\S+)\s+"
    r"\(`(?P<codegen_sha>[0-9a-f]{7,40})`\)\.",
    re.MULTILINE,
)
CORE = r"(?P<core>(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*)\.(?:0|[1-9][0-9]*))"
VERSION_PATTERN = re.compile(CORE + r"(?:rc(?P<rc>[1-9][0-9]*))?")
PRODUCER_TAG = re.compile("v" + CORE + r"(?:-rc\.(?P<rc>[1-9][0-9]*))?")


def release_order(version: re.Match) -> tuple[float, ...]:
    """A key that sorts releases; a candidate comes before its final release."""
    candidate = float(version["rc"] or "inf")
    return (*map(int, version["core"].split(".")), candidate)


@dataclass(frozen=True)
class RepositoryPins:
    version: str
    readme: str
    changelog: str
    gitlinks: dict[str, str]


@dataclass(frozen=True)
class ReleasePins(RepositoryPins):
    engine_version: str
    codegen_version: str


def read_repository_pins() -> RepositoryPins:
    listed = subprocess.run(
        ["git", "ls-tree", "HEAD", "--", ENGINE, CODEGEN],
        cwd=ROOT,
        check=True,
        text=True,
        capture_output=True,
    )
    gitlinks = {}
    for row in listed.stdout.splitlines():
        match = re.fullmatch(r"160000 commit ([0-9a-f]{40})\t(.+)", row)
        if match is None:
            raise AssertionError(f"expected a mode-160000 gitlink, got {row!r}")
        sha, path = match.groups()
        gitlinks[path] = sha
    if set(gitlinks) != {ENGINE, CODEGEN}:
        raise AssertionError(f"expected both dependency gitlinks, got {gitlinks!r}")
    return RepositoryPins(
        version=(ROOT / "VERSION").read_text(encoding="utf-8").strip(),
        readme=(ROOT / "README.md").read_text(encoding="utf-8"),
        changelog=(ROOT / "CHANGELOG.md").read_text(encoding="utf-8"),
        gitlinks=gitlinks,
    )


def read_release_pins() -> ReleasePins:
    pins = read_repository_pins()
    return ReleasePins(
        version=pins.version,
        readme=pins.readme,
        changelog=pins.changelog,
        gitlinks=pins.gitlinks,
        engine_version=(ROOT / ENGINE / "VERSION").read_text(encoding="utf-8").strip(),
        codegen_version=metadata.version("pineforge-codegen"),
    )


def repository_pin_errors(pins: RepositoryPins) -> dict[str, str]:
    errors = {}
    version = VERSION_PATTERN.fullmatch(pins.version)
    if version is None:
        return {"VERSION": f"expected N.N.N or N.N.NrcM, got {pins.version!r}"}

    def equal(key, actual, expected):
        if actual != expected:
            errors[key] = f"expected {expected!r}, got {actual!r}"

    def prefix(document, path, short):
        sha = pins.gitlinks[path]
        if not sha.startswith(short):
            errors[f"{document} {path}"] = (
                f"{short!r} is not a prefix of gitlink {sha!r}"
            )

    matches = list(README_PIN.finditer(pins.readme))
    if len(matches) != 1:
        errors["README.md pin sentence"] = (
            f"expected one pin sentence, found {len(matches)}"
        )
    else:
        match = matches[0]
        tag = match.group("engine_tag")
        engine = PRODUCER_TAG.fullmatch(tag)
        own = release_order(version)
        if (
            engine is None
            or not own[:2] <= release_order(engine) <= own
            or (engine["rc"] and not version["rc"])
        ):
            errors["README.md engine tag"] = (
                f"expected a release of {own[0]}.{own[1]} up to {pins.version!r}, "
                f"got {tag!r}"
            )
        equal("README.md codegen tag", match.group("codegen_tag"), tag)
        for name, path in (("engine", ENGINE), ("codegen", CODEGEN)):
            prefix("README.md", path, match.group(f"{name}_sha"))

    for section in re.split(r"(?m)^## ", pins.changelog)[1:]:
        heading, _, entry = section.partition("\n")
        if heading.strip() == "Unreleased":
            continue
        equal("CHANGELOG.md release", heading.split(" ", 1)[0], pins.version)
        for path in (ENGINE, CODEGEN):
            shorts = re.findall(
                rf"`{re.escape(path)}`\s+(?:\(\s*)?`([0-9a-f]{{7,40}})`", entry
            )
            if len(shorts) != 1:
                errors[f"CHANGELOG.md {path}"] = (
                    f"expected one top-entry pin, found {len(shorts)}"
                )
            else:
                prefix("CHANGELOG.md", path, shorts[0])
        break
    else:
        errors["CHANGELOG.md release"] = "missing versioned entry"
    return errors


def release_pin_errors(pins: ReleasePins) -> dict[str, str]:
    errors = repository_pin_errors(pins)
    match = README_PIN.search(pins.readme)
    if match is None:
        return errors
    tag = match.group("engine_tag")
    version = tag.removeprefix("v").replace("-rc.", "rc")

    engine_versions = (version,)
    if "rc" in version:
        engine_versions += (tag.removeprefix("v"), tag)
    if pins.engine_version not in engine_versions:
        errors["engine VERSION"] = (
            f"expected one of {engine_versions!r}, got {pins.engine_version!r}"
        )
    if pins.codegen_version != version:
        errors["pineforge-codegen version"] = (
            f"expected {version!r}, got {pins.codegen_version!r}"
        )
    return errors


class RepositoryReleasePinTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.pins = read_repository_pins()

    def assert_errors(self, pins, expected_keys):
        errors = repository_pin_errors(pins)
        self.assertEqual(set(errors), set(expected_keys), errors)
        return errors

    def change_readme_field(self, pins, field, value):
        match = README_PIN.search(pins.readme)
        self.assertIsNotNone(match, "README release pin sentence must be present")
        start, end = match.span(field)
        return replace(pins, readme=pins.readme[:start] + value + pins.readme[end:])

    def test_live_release_pins_agree(self):
        self.assert_errors(self.pins, ())

    def test_version_stays_in_the_minor_of_its_engine_and_not_below_it(self):
        for version, tag, fits in (
            ("2.0.0", "v2.0.0", True),
            ("2.0.10", "v2.0.9", True),
            ("2.0.1rc1", "v2.0.0", True),
            ("2.0.1rc2", "v2.0.1-rc.1", True),
            ("2.0.0", "v2.0.1", False),
            ("2.1.0", "v2.0.0", False),
            ("3.0.0", "v2.0.0", False),
            ("2.0.1rc1", "v2.0.1", False),
            ("2.0.1", "v2.0.1-rc.1", False),
            ("2.0.1", "2.0.0", False),
            ("2.0.1", "v2.0.0rc1", False),
        ):
            with self.subTest(version=version, engine=tag):
                pins = self.change_readme_field(self.pins, "engine_tag", tag)
                pins = self.change_readme_field(pins, "codegen_tag", tag)
                heading = f"## {self.pins.version} "
                changelog = pins.changelog.replace(heading, f"## {version} ", 1)
                errors = repository_pin_errors(
                    replace(pins, version=version, changelog=changelog)
                )
                self.assertEqual(
                    set(errors), set() if fits else {"README.md engine tag"}
                )

    def test_codegen_of_another_release_is_rejected(self):
        changed = self.change_readme_field(self.pins, "codegen_tag", "v0.0.1")
        self.assert_errors(changed, ("README.md codegen tag",))

    def test_reader_one_character_readme_typo_is_rejected(self):
        match = README_PIN.search(self.pins.readme)
        self.assertIsNotNone(match, "README release pin sentence must be present")
        for name, path in (("engine", ENGINE), ("codegen", CODEGEN)):
            with self.subTest(dependency=name):
                short = match.group(f"{name}_sha")
                typo = short[:-1] + format((int(short[-1], 16) + 1) % 16, "x")
                changed = self.change_readme_field(self.pins, f"{name}_sha", typo)
                key = f"README.md {path}"
                errors = self.assert_errors(changed, (key,))
                self.assertIn(typo, errors[key])
                self.assertIn(self.pins.gitlinks[path], errors[key])

    def test_codegen_gitlink_change_is_rejected(self):
        sha = self.pins.gitlinks[CODEGEN]
        moved = format((int(sha[0], 16) + 1) % 16, "x") + sha[1:]
        changed = replace(self.pins, gitlinks={**self.pins.gitlinks, CODEGEN: moved})
        errors = self.assert_errors(
            changed, (f"README.md {CODEGEN}", f"CHANGELOG.md {CODEGEN}")
        )
        for error in errors.values():
            self.assertIn(moved, error)

    def test_historical_changelog_pins_cannot_replace_missing_top_pins(self):
        changed = replace(
            self.pins,
            changelog=(
                f"# Changelog\n\n## Unreleased\n\n## {self.pins.version} (2026-10-23)\n"
                "\nNo dependency pins in this entry.\n\n" + self.pins.changelog
            ),
        )
        errors = self.assert_errors(
            changed, (f"CHANGELOG.md {ENGINE}", f"CHANGELOG.md {CODEGEN}")
        )
        for error in errors.values():
            self.assertEqual(error, "expected one top-entry pin, found 0")

    def test_missing_readme_sentence_is_rejected(self):
        matches = list(README_PIN.finditer(self.pins.readme))
        self.assertEqual(len(matches), 1, "control requires one valid pin sentence")
        start, end = matches[0].span()
        readme = self.pins.readme
        changed = replace(self.pins, readme=readme[:start] + readme[end:])
        errors = self.assert_errors(changed, ("README.md pin sentence",))
        self.assertEqual(
            errors["README.md pin sentence"], "expected one pin sentence, found 0"
        )

    def test_pypi_readme_documents_transpile_requirement(self):
        with (ROOT / "pyproject.toml").open("rb") as config:
            project = tomllib.load(config)["project"]
        (requirement,) = project["optional-dependencies"]["transpile"]
        description = (ROOT / project["readme"]).read_text(encoding="utf-8")
        self.assertIn(f"`{requirement}`", description)

    def test_setup_instructions_do_not_duplicate_release_pins(self):
        # Catch stale pins after a bump too, without matching minimum versions.
        pin = re.compile(
            r"\b(?:pineforge-codegen==|with codegen\s+v?|"
            rf"(?:submodules|pins)\s+target\s+v){VERSION_PATTERN.pattern}"
        )
        for path in ("README.md", "PYPI_README.md", "docs/study-spec.md"):
            with self.subTest(document=path):
                text = (ROOT / path).read_text(encoding="utf-8")
                self.assertEqual([match[0] for match in pin.finditer(text)], [])


class ReleasePinTests(RepositoryReleasePinTests):
    @classmethod
    def setUpClass(cls):
        cls.pins = read_release_pins()
        cls.producers = cls.pins.codegen_version

    def assert_errors(self, pins, expected_keys):
        errors = release_pin_errors(pins)
        self.assertEqual(set(errors), set(expected_keys), errors)
        return errors

    def test_reader_old_engine_gitlink_is_rejected(self):
        old_engine = "dfe5f367e8935ef549ee7a8a38c1d437d1e8e42e"
        changed = replace(
            self.pins,
            gitlinks={**self.pins.gitlinks, ENGINE: old_engine},
            engine_version="1.6.2",
        )
        errors = self.assert_errors(
            changed,
            (f"README.md {ENGINE}", f"CHANGELOG.md {ENGINE}", "engine VERSION"),
        )
        for document in ("README.md", "CHANGELOG.md"):
            self.assertIn(old_engine, errors[f"{document} {ENGINE}"])
        self.assertIn("1.6.2", errors["engine VERSION"])
        self.assertIn(self.producers, errors["engine VERSION"])

    def test_final_dependency_versions_must_match_the_documented_release(self):
        for field, key in (
            ("engine_version", "engine VERSION"),
            ("codegen_version", "pineforge-codegen version"),
        ):
            with self.subTest(field=field):
                changed = replace(self.pins, **{field: self.producers + "rc1"})
                errors = self.assert_errors(changed, (key,))
                self.assertIn(self.producers + "rc1", errors[key])
                self.assertIn(self.producers, errors[key])

    def test_changing_version_requires_docs_to_follow(self):
        major = int(self.pins.version.split(".")[0]) + 1
        changed = replace(self.pins, version=f"{major}.0.0")
        self.assert_errors(changed, ("README.md engine tag", "CHANGELOG.md release"))

    def test_release_candidate_spelling_map(self):
        for version, tag in (
            ("1.6.2rc1", "v1.6.2-rc.1"),
            ("2.10.0rc12", "v2.10.0-rc.12"),
        ):
            pins = self.change_readme_field(self.pins, "engine_tag", tag)
            pins = self.change_readme_field(pins, "codegen_tag", tag)
            pins = replace(
                pins,
                version=version,
                changelog=pins.changelog.replace(
                    f"## {self.pins.version} ", f"## {version} ", 1
                ),
                codegen_version=version,
            )
            for engine_version in (version, tag, tag.removeprefix("v")):
                with self.subTest(version=version, engine_version=engine_version):
                    self.assert_errors(replace(pins, engine_version=engine_version), ())
            self.assert_errors(
                replace(pins, engine_version="1.6.2", codegen_version="1.6.2"),
                ("engine VERSION", "pineforge-codegen version"),
            )
            core, number = version.split("rc")
            wrong_version = f"{core}rc{int(number) + 1}"
            pins = replace(pins, engine_version=version)
            for field, key in (
                ("engine_version", "engine VERSION"),
                ("codegen_version", "pineforge-codegen version"),
            ):
                with self.subTest(version=version, field=field):
                    errors = self.assert_errors(
                        replace(pins, **{field: wrong_version}), (key,)
                    )
                    self.assertIn(wrong_version, errors[key])
