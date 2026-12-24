"""store 서비스 원본 대조 하네스.

같은 시드 데이터베이스의 사본에 (a) 파이썬 원본 서비스와 (b) C++ 이식 서비스를 각각 적용하고,
호출 기록(결과 갈래, 사유 문구, 결과 구조, 시계·식별자 호출 순서)과 두 결과 디비의 전 테이블
전 행을 비교한다. 계약 = store 트랙 구현 계약 §9 "원본 대조".

작업 폴더 구조:
    <work>/cases.txt                 파이썬이 만든 사례 목록
    <work>/<case>/seed.db            시드(연결을 닫고 WAL 을 비운 상태)
    <work>/<case>/ops.txt            호출 목록(탭 구분, 문자열 필드는 UTF-8 퍼센트 인코딩)
    <work>/<case>/race.sql           있으면 사례의 첫 시계 호출이 둘째 연결로 실행한다
    <work>/<case>/python.db|log      파이썬 원본 결과
    <work>/<case>/native.db|log      네이티브 결과(NoteExTests "[store-parity]")
    <work>/native_cases.txt          네이티브가 실제로 처리한 사례 목록

명령:
    prepare --work DIR           시드 생성 + 파이썬 실행
    compare --work DIR           네이티브 산출과 대조
    run --exe PATH --work DIR    prepare, 실행 파일 기동, compare
    --self-test                  비교기가 차이를 실제로 검출하는지 확인

종료 코드: 0 일치(자기시험 통과) / 1 불일치·산출 누락·사례 0건 / 2 사용법·환경 오류
"""

from __future__ import annotations

import argparse
import json
import logging
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile
from collections import Counter
from collections.abc import Callable
from dataclasses import dataclass, field, replace
from pathlib import Path
from types import SimpleNamespace
from urllib.parse import quote

REPO_ROOT = Path(__file__).resolve().parents[3]
SOURCE_ROOT = REPO_ROOT / "src"
sys.path.insert(0, str(SOURCE_ROOT))

import pynote  # noqa: E402

# editable 설치가 다른 트리를 가리키므로 이 저장소의 원본이 로드됐는지 확인한다.
if not Path(pynote.__file__).resolve().is_relative_to(SOURCE_ROOT.resolve()):
    raise SystemExit(f"pynote 가 이 트리 밖에서 로드되었습니다: {pynote.__file__}")

from pynote.application import document_service as document_module  # noqa: E402
from pynote.application.card_service import CardService  # noqa: E402
from pynote.application.history_service import HistoryService  # noqa: E402
from pynote.application.purge_service import PurgeService  # noqa: E402
from pynote.domain.events import EditEvent, EventSource, EventType  # noqa: E402
from pynote.domain.models import (  # noqa: E402
    CaptureOperationSource,
    Card,
    CardRevision,
    CardSource,
    Document,
    NewCaptureOperation,
    NewCard,
    RevisionSource,
    SplitPolicy,
)
from pynote.infrastructure.database import Database  # noqa: E402
from pynote.infrastructure.repositories import (  # noqa: E402
    CardCompareAndSwapError,
    Repositories,
    text_hash,
)

DAY_US = 24 * 60 * 60 * 1_000_000
CLOCK_BASE = 100 * DAY_US
CLOCK_STEP = 1_000
# 보존 기간 판정이 읽는 첫 시계 값.
FIRST_CLOCK = CLOCK_BASE + CLOCK_STEP
TEST_TAG = "[store-parity]"
ENV_DIR = "NOTEEX_STORE_PARITY_DIR"
INTERNAL = "<internal>"
UNTOUCHED = "<untouched>"
NULL_REVISION_PREFIX = "카드의 현재 리비전이 없습니다"
MAX_REPORTED = 12


# ---------------------------------------------------------------------------------------------
# 인코딩과 호출 기술
# ---------------------------------------------------------------------------------------------
def enc(value: str) -> str:
    return quote(value.encode("utf-8"), safe="")


def opt_text(value: str | None) -> str:
    return "N" if value is None else "S:" + enc(value)


def opt_int(value: int | None) -> str:
    return "N" if value is None else str(value)


@dataclass(frozen=True)
class Op:
    name: str
    args: tuple[str, ...]
    nested: bool = False

    def line(self) -> str:
        return "\t".join([self.name, "1" if self.nested else "0", *(enc(a) for a in self.args)])


def purge_card(card_id: str, days: int = 30, *, nested: bool = False) -> Op:
    return Op("purge_card", (card_id, str(days)), nested)


def purge_document(document_id: str, days: int = 30, *, nested: bool = False) -> Op:
    return Op("purge_document", (document_id, str(days)), nested)


def restore(card_id: str, revision_id: str, *, nested: bool = False) -> Op:
    return Op("history_restore", (card_id, revision_id), nested)


def list_revisions(card_id: str) -> Op:
    return Op("history_list_revisions", (card_id,))


def list_events(document_id: str) -> Op:
    return Op("history_list_events", (document_id,))


def get_revision(revision_id: str) -> Op:
    return Op("history_get_revision", (revision_id,))


def diff(before: str, after: str) -> Op:
    return Op("history_diff", (before, after))


def check_invariant(card_id: str) -> Op:
    return Op("history_assert", (card_id,))


def next_title() -> Op:
    return Op("document_next_title", ())


def create_document(title: str | None = None, *, nested: bool = False) -> Op:
    return Op("document_create", ("0" if title is None else "1", title or ""), nested)


def card_restore(card_id: str, *, nested: bool = False) -> Op:
    return Op("card_restore", (card_id,), nested)


def card_move(card_id: str, before: str | None = None, *, nested: bool = False) -> Op:
    return Op("card_move", (card_id, "0" if before is None else "1", before or ""), nested)


def card_delete(
    card_id: str,
    expected: str | None = None,
    require_empty: bool = False,
    *,
    nested: bool = False,
) -> Op:
    return Op(
        "card_soft_delete",
        (
            card_id,
            "0" if expected is None else "1",
            expected or "",
            "1" if require_empty else "0",
        ),
        nested,
    )


# ---------------------------------------------------------------------------------------------
# 시드 구성
# ---------------------------------------------------------------------------------------------
class Seed:
    """파이썬 원본 서비스·저장소로 정상 상태를 만들고, 서비스가 못 만드는 상태만 raw SQL 이다."""

    def __init__(self, path: Path) -> None:
        self.database = Database(path)
        self.repos = Repositories(self.database)
        self.connection = self.database.connection
        self._counter = 0

    def close(self) -> None:
        self.database.close()

    def _next_id(self) -> str:
        self._counter += 1
        return f"seed-id-{self._counter}"

    def sql(self, statement: str, *parameters: object) -> None:
        self.connection.execute(statement, parameters)

    def doc(
        self,
        document_id: str = "doc",
        title: str = "시드 문서",
        *,
        created: int = 1_000,
        updated: int = 1_000,
        archived: int | None = None,
        trashed: int | None = None,
    ) -> str:
        self.repos.create_document(
            Document(document_id, title, created, updated, archived, trashed)
        )
        return document_id

    def trash_document(self, document_id: str, at: int) -> None:
        document = self.repos.get_document(document_id)
        assert document is not None
        self.repos.update_document(replace(document, trashed_at_us=at))

    def card(
        self,
        card_id: str,
        body: str,
        position: int,
        document_id: str = "doc",
        *,
        created: int = 2_000,
    ) -> Card:
        return self.repos.create_cards(
            NewCaptureOperation(
                id=f"{card_id}-op",
                document_id=document_id,
                source=CaptureOperationSource.TYPING,
                split_policy=SplitPolicy.KEEP,
                original_text=None,
                created_at_us=created,
            ),
            [
                NewCard(
                    id=card_id,
                    revision_id=f"{card_id}-rev-1",
                    event_id=f"{card_id}-ev-1",
                    position_key=position,
                    body=body,
                    card_source=CardSource.TYPING,
                    event_source=EventSource.TYPING,
                    revision_source=RevisionSource.EDIT,
                    created_at_us=created,
                )
            ],
        )[0]

    def split_cards(
        self,
        operation_id: str,
        cards: list[tuple[str, str, int]],
        document_id: str = "doc",
    ) -> None:
        """원문을 가진 분할 입력 작업 하나에 카드 여러 장을 만든다."""
        self.repos.create_cards(
            NewCaptureOperation(
                id=operation_id,
                document_id=document_id,
                source=CaptureOperationSource.PASTE,
                split_policy=SplitPolicy.SPLIT_BY_BLANK_LINE,
                original_text="\n\n".join(body for _, body, _ in cards),
                created_at_us=2_000,
            ),
            [
                NewCard(
                    id=card_id,
                    revision_id=f"{card_id}-rev-1",
                    event_id=f"{card_id}-ev-1",
                    position_key=position,
                    body=body,
                    card_source=CardSource.PASTE,
                    event_source=EventSource.PASTE,
                    revision_source=RevisionSource.EDIT,
                    created_at_us=2_000,
                )
                for card_id, body, position in cards
            ],
        )

    def revise(self, card_id: str, body: str, revision_id: str) -> None:
        """부모 사슬을 가진 새 리비전으로 카드를 전진시킨다."""
        with self.database.transaction():
            card = self.repos.get_card(card_id)
            assert card is not None and card.current_revision_id is not None
            event = self.repos.create_event(
                EditEvent(
                    None,
                    f"{revision_id}-ev",
                    None,
                    card.document_id,
                    card.id,
                    EventType.UPDATE,
                    EventSource.EDIT,
                    3_000,
                    "{}",
                )
            )
            assert event.event_seq is not None
            self.repos.create_revision(
                CardRevision(
                    revision_id,
                    card.id,
                    event.event_seq,
                    card.current_revision_id,
                    body,
                    text_hash(body),
                    RevisionSource.EDIT,
                    3_000,
                )
            )
            self.repos.advance_card_revision(
                replace(
                    card,
                    body=body,
                    body_hash=text_hash(body),
                    current_revision_id=revision_id,
                    updated_at_us=3_000,
                ),
                expected_revision_id=card.current_revision_id,
            )

    def soft_delete(self, card_id: str, at: int = 5_000) -> None:
        CardService(
            self.database, self.repos, clock=lambda: at, id_factory=self._next_id
        ).soft_delete(card_id)

    def event(
        self,
        event_id: str,
        details: str,
        *,
        card_id: str | None = None,
        document_id: str = "doc",
        event_type: EventType = EventType.SPLIT,
    ) -> int:
        stored = self.repos.create_event(
            EditEvent(
                None,
                event_id,
                None,
                document_id,
                card_id,
                event_type,
                EventSource.SYSTEM,
                4_000,
                details,
            )
        )
        assert stored.event_seq is not None
        return stored.event_seq

    def lineage(self, parent: str, child: str, event_seq: int, relation: str = "split") -> None:
        self.sql(
            "INSERT INTO card_lineage(parent_card_id, child_card_id, event_seq, relation_type)"
            " VALUES (?, ?, ?, ?)",
            parent,
            child,
            event_seq,
            relation,
        )

    def shared_event(
        self,
        event_id: str,
        parent: str,
        child: str,
        details: str,
        *,
        card_id: str | None = None,
        relation: str = "split",
    ) -> int:
        seq = self.event(event_id, details, card_id=card_id)
        self.lineage(parent, child, seq, relation)
        return seq

    def draft(
        self,
        draft_id: str,
        card_id: str | None,
        base_revision_id: str | None,
        text: str = '초안 "따옴표" \\ 😀',
        document_id: str = "doc",
    ) -> None:
        self.sql(
            "INSERT INTO drafts(id, document_id, card_id, draft_kind, base_revision_id,"
            " draft_text, draft_hash, cursor_position_qchar, updated_at_us)"
            " VALUES (?, ?, ?, ?, ?, ?, ?, 3, 9)",
            draft_id,
            document_id,
            card_id,
            "new" if card_id is None else "edit",
            base_revision_id,
            text,
            text_hash(text),
        )

    def binding(self, card_id: str) -> None:
        self.sql(
            "INSERT INTO card_file_bindings(card_id, path, path_key, encoding, bom, newline,"
            " trailing_newline, synced_size, synced_mtime_ns, synced_hash, bound_at_us,"
            " synced_at_us) VALUES (?, ?, ?, 'utf-8', 0, 'crlf', 1, 12, 34, 'h', 56, 78)",
            card_id,
            f"C:\\메모\\{card_id}.txt",
            f"c:\\메모\\{card_id}.txt",
        )

    def ui_state(
        self,
        document_id: str,
        selected: str | None,
        editor: str | None,
        base_revision: str | None,
    ) -> None:
        self.sql(
            "INSERT INTO document_ui_states(document_id, selected_card_id,"
            " list_scroll_position, sort_mode, editor_card_id, editor_base_revision_id,"
            " editor_cursor_qchar, updated_at_us) VALUES (?, ?, 3, 'position', ?, ?, 4, 1)",
            document_id,
            selected,
            editor,
            base_revision,
        )

    def window(self, window_id: str, ids: str, active: str | None = None) -> None:
        self.sql(
            "INSERT INTO workspace_windows(window_id, open_document_ids_json,"
            " active_document_id, updated_at_us) VALUES (?, ?, ?, 1)",
            window_id,
            ids,
            active,
        )

    def drop_triggers(self, *names: str) -> None:
        # 서비스가 만들 수 없는 손상 상태를 만들려면 불변조건 트리거를 먼저 걷어야 한다.
        for name in names:
            self.sql(f"DROP TRIGGER {name}")

    def fail_on(self, label: str, event: str, table: str, when: str = "") -> None:
        """지정 문장을 RAISE(ABORT) 로 실패시키는 트리거를 건다."""
        self.sql(
            f"CREATE TRIGGER {label} {event} ON {table} {when}"
            f" BEGIN SELECT RAISE(ABORT, '{label}'); END"
        )


# ---------------------------------------------------------------------------------------------
# 사례
# ---------------------------------------------------------------------------------------------
@dataclass(frozen=True)
class Plan:
    ops: list[Op]
    # "갈래" 또는 "갈래:파이썬 사유의 부분 문자열". 시드가 의도한 갈래에 닿는지 확인한다.
    expect: list[str]
    race: str | None = None


CASES: list[tuple[str, Callable[[Seed], Plan]]] = []


def case(name: str) -> Callable[[Callable[[Seed], Plan]], Callable[[Seed], Plan]]:
    def register(function: Callable[[Seed], Plan]) -> Callable[[Seed], Plan]:
        CASES.append((name, function))
        return function

    return register


def sql_text(value: str) -> str:
    return "'" + value.replace("'", "''") + "'"


# --- 카드 영구 삭제 ---------------------------------------------------------------------------
BODY_A = '민감 본문 "따옴표" \\역슬래시\\ 😀\n둘째 줄\t탭\x01'


def two_cards(seed: Seed, body: str = BODY_A) -> None:
    seed.doc()
    seed.card("a", body, 1_024)
    seed.card("b", "남길 카드 b", 2_048)


def rich_card_seed(seed: Seed) -> None:
    """카드 삭제의 모든 문장이 행을 건드리는 시드."""
    seed.doc()
    seed.doc("other-doc", "다른 문서")
    seed.split_cards("split-op", [("a", "민감 A 원문", 1_024), ("b", "남길 B", 2_048)])
    seed.card("c", "남길 C", 3_072)
    seed.card("x", "다른 문서 카드", 1_024, "other-doc")
    seed.revise("a", "민감 A 둘째", "a-rev-2")
    seed.revise("a", BODY_A, "a-rev-3")
    details = json.dumps(
        {"parents": ["a"], "rev": ["a-rev-1", "a-rev-3"], "body": BODY_A},
        ensure_ascii=False,
    )
    seed.shared_event("shared-null", "a", "b", details)
    seed.shared_event("shared-other", "c", "a", details, card_id="c", relation="merge")
    seed.shared_event("shared-self", "a", "c", details, card_id="a")
    seed.binding("a")
    seed.binding("b")
    seed.draft("draft-a", "a", "a-rev-3")
    seed.draft("draft-new", None, None)
    seed.ui_state("doc", "a", "a", "a-rev-2")
    seed.ui_state("other-doc", "x", "x", "a-rev-1")
    seed.soft_delete("a")


@case("purge_card_rich")
def _(seed: Seed) -> Plan:
    rich_card_seed(seed)
    return Plan([purge_card("a")], ["Ok"])


@case("purge_card_twice_and_sibling")
def _(seed: Seed) -> Plan:
    rich_card_seed(seed)
    seed.soft_delete("b")
    return Plan(
        [purge_card("a"), purge_card("a"), purge_card("b")],
        ["Ok", "NotFound:존재하지 않는 카드", "Ok"],
    )


@case("purge_card_simple_no_shared")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    seed.soft_delete("a")
    return Plan([purge_card("a")], ["Ok"])


@case("purge_card_ui_base_revision_only")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    seed.revise("a", "a 둘째", "a-rev-2")
    seed.ui_state("doc", "b", "b", "a-rev-1")
    seed.soft_delete("a")
    return Plan([purge_card("a")], ["Ok"])


@case("purge_card_empty_body")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    seed.revise("a", "", "a-rev-2")
    seed.shared_event("shared", "a", "b", '{"v": "a a-rev-2 그대로"}')
    seed.soft_delete("a")
    return Plan([purge_card("a")], ["Ok"])


def overlap_case(body: str) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        two_cards(seed, body)
        seed.revise("a", body, "a-rev-2")
        details = json.dumps(
            {
                "id": "a",
                "body": body,
                "rev": "a-rev-1",
                "mixed": f"a|{body}|a-rev-2|[purge로 소거됨]",
            },
            ensure_ascii=False,
        )
        seed.shared_event("shared", "a", "b", details)
        seed.soft_delete("a")
        return Plan([purge_card("a")], ["Ok"])

    return build


# 본문이 표지의 부분 문자열, 표지 전체, 리비전 id 와 동일한 경우. 치환은 순서대로 하나씩이다.
for _name, _body in (
    ("marker_substring_purge", "purge"),
    ("marker_substring_tail", "거됨]"),
    ("marker_whole", "[purge로 소거됨]"),
    ("body_is_revision_id", "a-rev-1"),
    ("body_contains_revision_id", "앞 a-rev-2 뒤"),
):
    CASES.append((f"purge_card_{_name}", overlap_case(_body)))


@case("purge_card_shared_event_missing_row")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    seed.shared_event("shared", "a", "b", '{"v": "a"}')
    seed.soft_delete("a")
    # 존재하지 않는 사건을 가리키는 계보는 외래키를 꺼야만 만들 수 있다.
    seed.sql("PRAGMA foreign_keys = OFF")
    seed.lineage("a", "b", 9_999)
    seed.sql("PRAGMA foreign_keys = ON")
    return Plan([purge_card("a")], ["Ok"])


JSON_PAYLOADS: dict[str, str] = {
    "array": r'["a", 1, 2.5, ["BODY", {"k": "a-rev-1"}], null, true, false, []]',
    "string": '"앞 a 뒤 a-rev-1"',
    "number": "12345",
    "float_top": "-0.0",
    "null_top": "null",
    "true_top": "true",
    "empty_containers": '{"a": [], "b": {}, "c": ""}',
    "dup_keys": (
        '{"a": 1, "b": {"x": "a", "x": "a-rev-1", "y": 1}, "a": {"z": 2, "z": "BODY"},'
        ' "c": [], "b": {"q": 3}}'
    ),
    "floats": (
        '{"f": [1.0, 1e16, 1.5e-7, -0.0, 1E400, -1E400, 1e-400, -1e-400, 0.1, 100.0, 1e15,'
        " 1e-4, 1e-5, 123456789012345678.0, 2.675, 5e-324, 1.7976931348623157e308,"
        " 9007199254740993.0, 1.0E+2, NaN, Infinity, -Infinity]}"
    ),
    "big_ints": (
        '{"i": [9223372036854775807, 9223372036854775808, -9223372036854775809,'
        " 123456789012345678901234567890, -0, 0, -17]}"
    ),
    "digits_at_limit": '{"i": ' + "7" * 4_300 + "}",
    "escapes": (
        r'{"e": "\u00e9 \ud83d\ude00 \/ \" \\ \b \f \n \r \t \u0001 \u001f \u007f'
        r' \u2028 \u0041 \u0000", "k\u00e9y": "é😀 한글", "p": "C:\\dir\\a"}'
    ),
    "keys_hold_secret": (
        '{"a": "a", "SECRET-a-rev-1": {"a": 1, "nested a key": "x"}, "BODY": "BODY"}'
    ),
    "existing_redaction_keys": (
        '{"m": 1, "purge_redacted": false, "z": 2, "redacted_at_us": "old", "tail": "a"}'
    ),
    "outer_whitespace": ' \t\r\n {"a" : "a" , "b" : [ 1 , 2 ] } \n\r\t ',
    "deep_nesting": "[" * 500 + '"a"' + "]" * 500,
}
INVALID_PAYLOADS: dict[str, str] = {
    "trailing_garbage": "{} x",
    "leading_zero": "01",
    "single_quotes": "{'a': 1}",
    "raw_control": '{"a": "x\ty"}',
    "nbsp_prefix": "\u00a0{}",
    "bom_prefix": "\ufeff{}",
    "empty_text": "",
    "digits_over_limit": "7" * 4_301,
    "trailing_comma": "[1,]",
    "bad_escape": r'"\x41"',
    "lone_dot": "1.",
}


def payload_case(payload: str, branch: str) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        body = '본문값 "q" \\ 😀'
        two_cards(seed, body)
        literal = json.dumps(body, ensure_ascii=False)
        details = payload.replace('"BODY"', literal)
        seed.shared_event("shared", "a", "b", details)
        seed.soft_delete("a")
        return Plan([purge_card("a")], [branch])

    return build


for _name, _payload in JSON_PAYLOADS.items():
    CASES.append((f"purge_json_{_name}", payload_case(_payload, "Ok")))
for _name, _payload in INVALID_PAYLOADS.items():
    CASES.append((f"purge_json_bad_{_name}", payload_case(_payload, "Invalid")))


@case("purge_json_bad_after_good_rolls_back")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    seed.shared_event("good", "a", "b", '{"v": "a"}')
    seed.shared_event("bad", "b", "a", "{oops")
    seed.soft_delete("a")
    return Plan([purge_card("a")], ["Invalid"])


@case("purge_card_control_and_unicode_ids_in_details")
def _(seed: Seed) -> Plan:
    two_cards(seed, "한글\x1f본문\x7f")
    details = json.dumps({"v": "a 한글\x1f본문\x7f", "n": [1, {"a-rev-1": "a-rev-1"}]})
    seed.shared_event("shared", "a", "b", details)
    seed.soft_delete("a")
    return Plan([purge_card("a")], ["Ok"])


# --- 분할·병합 그래프 -------------------------------------------------------------------------
def legacy_graph(seed: Seed, relation: str) -> None:
    """tests/integration/conftest.py 의 legacy_graph_factory 와 같은 저장 형태를 만든다."""
    seed.doc()
    if relation == "split":
        parents, children = [("p1", "민감 A\n\n민감 B")], [("c1", "민감 A"), ("c2", "민감 B")]
    else:
        parents, children = [("p1", "민감 A"), ("p2", "민감 B")], [("c1", "민감 A\n민감 B")]
    for index, (card_id, body) in enumerate(parents, start=1):
        seed.card(card_id, body, index * 1_024)
    details = json.dumps(
        {
            "mode": "blank_line" if relation == "split" else "merge",
            "parent_card_ids": [p for p, _ in parents],
            "parent_revision_ids": [f"{p}-rev-1" for p, _ in parents],
            "child_card_ids": [c for c, _ in children],
            "bodies": [b for _, b in parents],
            "left_neighbor_id": None,
        },
        ensure_ascii=False,
        separators=(",", ":"),
    )
    for card_id, _body in parents:
        seed.soft_delete(card_id, at=20)
    seq = seed.event("transformation", details)
    for index, (card_id, body) in enumerate(children, start=1):
        seed.card(card_id, body, index * 1_024 + 10_000)
        for parent_id, _parent_body in parents:
            seed.lineage(parent_id, card_id, seq, relation)


@case("purge_split_parent")
def _(seed: Seed) -> Plan:
    legacy_graph(seed, "split")
    return Plan([purge_card("p1")], ["Ok"])


@case("purge_split_child_card_id_null")
def _(seed: Seed) -> Plan:
    legacy_graph(seed, "split")
    seed.soft_delete("c1")
    return Plan([purge_card("c1")], ["Ok"])


@case("purge_split_child_card_id_other")
def _(seed: Seed) -> Plan:
    legacy_graph(seed, "split")
    seed.soft_delete("c1")
    # 공유 사건의 card_id 가 다른 카드여야 조건부 NULL 변이가 잡힌다.
    seed.sql("UPDATE edit_events SET card_id = 'c2' WHERE event_id = 'transformation'")
    return Plan([purge_card("c1")], ["Ok"])


@case("purge_split_child_card_id_self")
def _(seed: Seed) -> Plan:
    legacy_graph(seed, "split")
    seed.soft_delete("c1")
    seed.sql("UPDATE edit_events SET card_id = 'c1' WHERE event_id = 'transformation'")
    return Plan([purge_card("c1")], ["Ok"])


@case("purge_merge_both_parents")
def _(seed: Seed) -> Plan:
    legacy_graph(seed, "merge")
    return Plan([purge_card("p1"), purge_card("p2")], ["Ok", "Ok"])


@case("purge_merge_child_then_parent")
def _(seed: Seed) -> Plan:
    legacy_graph(seed, "merge")
    seed.soft_delete("c1")
    return Plan([purge_card("c1"), purge_card("p2")], ["Ok", "Ok"])


@case("purge_card_many_shared_events")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    seed.card("c", "남길 c", 3_072)
    for index, details in enumerate(
        ('{"v": "a"}', '["a-rev-1"]', '"a"', "3", '{"purge_redacted": 1}'), start=1
    ):
        parent, child = ("a", "b") if index % 2 else ("c", "a")
        seed.shared_event(
            f"shared-{index}", parent, child, details, card_id=(None, "a", "b")[index % 3]
        )
    # 같은 사건을 가리키는 계보 두 줄은 한 번만 센다.
    seq = seed.event("shared-twice", '{"v": "a"}')
    seed.lineage("a", "b", seq)
    seed.lineage("c", "a", seq, "merge")
    seed.event("own-event", '{"v": "a"}', card_id="a")
    seed.soft_delete("a")
    return Plan([purge_card("a")], ["Ok"])


# --- 보존 기간 --------------------------------------------------------------------------------
BOUNDARY = FIRST_CLOCK - 30 * DAY_US


def retention_case(kind: str, deleted_at: int, days: int, branch: str) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        two_cards(seed)
        if kind == "card":
            seed.soft_delete("a", at=deleted_at)
            return Plan([purge_card("a", days)], [branch])
        seed.trash_document("doc", deleted_at)
        return Plan([purge_document("doc", days)], [branch])

    return build


for _kind in ("card", "document"):
    for _name, _at, _days, _branch in (
        ("boundary_equal", BOUNDARY, 30, "Ok"),
        ("boundary_one_short", BOUNDARY + 1, 30, "Invalid:지나지 않은"),
        ("zero_days", FIRST_CLOCK, 0, "Ok"),
        ("zero_days_future", FIRST_CLOCK + 1, 0, "Invalid:지나지 않은"),
        ("negative_days", 5_000, -1, "Invalid:0일 이상"),
        ("huge_days_2_62", 5_000, 2**62, "Invalid:지나지 않은"),
        ("max_product_days", 5_000, 106_751_991, "Invalid:지나지 않은"),
        ("overflow_product_days", 5_000, 106_751_992, "Invalid:지나지 않은"),
        ("negative_deleted_at_huge", -5_000, 2**62, "Invalid:지나지 않은"),
    ):
        CASES.append((f"purge_{_kind}_{_name}", retention_case(_kind, _at, _days, _branch)))


@case("purge_card_not_found")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    # 사유 문구에 실리는 식별자는 ASCII 로 둔다(계약 §9).
    return Plan([purge_card("missing"), purge_card("zz", -1)], ["NotFound", "NotFound"])


@case("purge_card_not_trashed")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    return Plan(
        [purge_card("a"), purge_card("a", -5)],
        ["Invalid:휴지통에 있는 카드만", "Invalid:0일 이상"],
    )


@case("purge_document_not_found_and_not_trashed")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    return Plan(
        [purge_document("zz"), purge_document("doc"), purge_document("doc", -1)],
        ["NotFound:존재하지 않는 문서", "Invalid:휴지통에 있는 문서만", "Invalid:0일 이상"],
    )


@case("purge_card_nested")
def _(seed: Seed) -> Plan:
    rich_card_seed(seed)
    return Plan([purge_card("a", nested=True)], ["Failed:중첩"])


for _name, _event, _table, _when in (
    (
        "first",
        "BEFORE UPDATE OF current_revision_id",
        "cards",
        "WHEN NEW.current_revision_id IS NULL",
    ),
    ("binding", "BEFORE DELETE", "card_file_bindings", ""),
    ("middle", "BEFORE DELETE", "card_revisions", ""),
    ("redact", "BEFORE UPDATE", "edit_events", ""),
    ("cards_delete", "BEFORE DELETE", "cards", ""),
    ("last", "BEFORE UPDATE", "capture_operations", ""),
):

    def _purge_card_fail(
        seed: Seed,
        name: str = _name,
        event: str = _event,
        table: str = _table,
        when: str = _when,
    ) -> Plan:
        rich_card_seed(seed)
        seed.fail_on(f"fail_{name}", event, table, when)
        return Plan([purge_card("a")], [f"Failed:fail_{name}"])

    CASES.append((f"purge_card_fail_{_name}", _purge_card_fail))


# --- 문서 영구 삭제 ---------------------------------------------------------------------------
def rich_document_seed(seed: Seed) -> None:
    seed.doc()
    seed.doc("keep-doc", "남는 문서")
    seed.doc("문서-😀", "유니코드 id")
    seed.split_cards("split-op", [("a", "민감 A", 1_024), ("b", "민감 B", 2_048)])
    seed.card("c", "C 원문 없음", 3_072)
    seed.card("k", "남는 카드", 1_024, "keep-doc")
    seed.revise("a", "A 둘째", "a-rev-2")
    seed.revise("a", "A 셋째", "a-rev-3")
    seed.revise("k", "K 둘째", "k-rev-2")
    seed.shared_event("shared", "a", "b", '{"v": "a"}')
    seed.binding("a")
    seed.binding("k")
    seed.draft("draft-a", "a", "a-rev-2")
    seed.draft("draft-new", None, None)
    seed.draft("draft-keep", "k", "k-rev-1", document_id="keep-doc")
    seed.ui_state("doc", "a", "b", "a-rev-1")
    seed.ui_state("keep-doc", "k", "k", "k-rev-2")
    seed.window("w-active", '["doc","keep-doc"]', "doc")
    seed.window("w-inactive", '["keep-doc", "doc"]', "keep-doc")
    seed.window(
        '창-"x"\t😀',
        '["keep-doc","\\ubb38\\uc11c-\\ud83d\\ude00","q\\t\\"\\\\\\/\\u0001"]',
        "문서-😀",
    )
    seed.window("w-only", '["doc"]', None)
    seed.window("w-empty", "[]", None)
    seed.trash_document("doc", 6_000)


@case("purge_document_rich")
def _(seed: Seed) -> Plan:
    rich_document_seed(seed)
    return Plan([purge_document("doc"), purge_document("doc")], ["Ok", "NotFound"])


@case("purge_document_zero_cards")
def _(seed: Seed) -> Plan:
    seed.doc()
    seed.doc("keep-doc", "남는 문서")
    seed.window("w1", '["doc","keep-doc"]', "doc")
    seed.ui_state("doc", None, None, None)
    seed.trash_document("doc", 6_000)
    return Plan([purge_document("doc")], ["Ok"])


@case("purge_document_ui_base_revision_only")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    seed.revise("a", "a 둘째", "a-rev-2")
    seed.ui_state("doc", None, None, "a-rev-1")
    seed.trash_document("doc", 6_000)
    return Plan([purge_document("doc")], ["Ok"])


@case("purge_document_cross_document_reference_fails")
def _(seed: Seed) -> Plan:
    two_cards(seed)
    seed.doc("keep-doc", "남는 문서")
    seed.ui_state("keep-doc", None, None, "a-rev-1")
    seed.trash_document("doc", 6_000)
    return Plan([purge_document("doc")], ["Failed:FOREIGN KEY"])


def window_case(ids: str, active: str | None, branch: str) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        two_cards(seed)
        seed.doc("keep-doc", "남는 문서")
        seed.window("w-good", '["doc","keep-doc"]', "doc")
        seed.window("w-bad", ids, active)
        seed.trash_document("doc", 6_000)
        return Plan([purge_document("doc")], [branch])

    return build


for _name, _ids, _active, _branch in (
    ("not_json", "nope", None, "Invalid"),
    ("object", "{}", None, "Invalid:형식"),
    ("string", '"doc"', None, "Invalid:형식"),
    ("number_in_list", '["doc", 1]', None, "Invalid:형식"),
    ("duplicate", '["keep-doc","keep-doc"]', None, "Invalid:형식"),
    ("duplicate_escaped", '["doc","\\u0064oc"]', None, "Invalid:형식"),
    ("active_missing", '["keep-doc"]', "doc", "Invalid:활성 문서"),
    ("whitespace_ok", ' [ "keep-doc" , "doc" ] ', "keep-doc", "Ok"),
):
    CASES.append((f"purge_document_window_{_name}", window_case(_ids, _active, _branch)))


@case("purge_document_nested")
def _(seed: Seed) -> Plan:
    rich_document_seed(seed)
    return Plan([purge_document("doc", nested=True)], ["Failed:중첩"])


for _name, _event, _table, _when in (
    (
        "first",
        "BEFORE UPDATE OF current_revision_id",
        "cards",
        "WHEN NEW.current_revision_id IS NULL",
    ),
    ("ui", "BEFORE UPDATE", "document_ui_states", ""),
    ("middle", "BEFORE DELETE", "edit_events", ""),
    ("window", "BEFORE UPDATE", "workspace_windows", "WHEN OLD.window_id = 'w-only'"),
    ("last", "BEFORE DELETE", "documents", ""),
):

    def _purge_document_fail(
        seed: Seed,
        name: str = _name,
        event: str = _event,
        table: str = _table,
        when: str = _when,
    ) -> Plan:
        rich_document_seed(seed)
        seed.fail_on(f"fail_{name}", event, table, when)
        return Plan([purge_document("doc")], [f"Failed:fail_{name}"])

    CASES.append((f"purge_document_fail_{_name}", _purge_document_fail))


# --- 이력 -------------------------------------------------------------------------------------
def history_seed(seed: Seed) -> None:
    seed.doc()
    seed.card("a", '첫 본문 한 줄\n둘째 줄 "q" \\ 😀\n셋째\n', 1_024)
    seed.revise("a", '첫 본문 두 줄\r\n둘째 줄 "q" \\ 🙂\n셋째\n넷째', "a-rev-2")
    seed.revise("a", "", "a-rev-3")
    seed.revise("a", "마지막\x01본문\u2028갈라짐", "a-rev-4")
    seed.card("b", "다른 카드", 2_048)


@case("history_queries")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    return Plan(
        [
            list_revisions("a"),
            list_events("doc"),
            get_revision("a-rev-2"),
            diff("a-rev-1", "a-rev-2"),
            diff("a-rev-2", "a-rev-1"),
            diff("a-rev-2", "a-rev-3"),
            diff("a-rev-3", "a-rev-4"),
            diff("a-rev-1", "a-rev-1"),
            check_invariant("a"),
        ],
        ["Ok"] * 9,
    )


@case("history_query_errors")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    return Plan(
        [
            list_revisions("zz"),
            list_events("zz"),
            get_revision("zz"),
            diff("zz", "a-rev-1"),
            diff("a-rev-1", "zz"),
            diff("a-rev-1", "b-rev-1"),
            check_invariant("zz"),
        ],
        [
            "NotFound:카드",
            "NotFound:문서",
            "NotFound:리비전",
            "NotFound:리비전",
            "NotFound:리비전",
            "Invalid:서로 다른 카드",
            "NotFound:카드",
        ],
    )


@case("history_queries_empty_document")
def _(seed: Seed) -> Plan:
    seed.doc()
    return Plan([list_events("doc")], ["Ok"])


@case("history_restore_ok")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    seed.soft_delete("b")
    return Plan(
        [restore("a", "a-rev-1"), restore("a", "a-rev-3"), list_revisions("a"), list_events("doc")],
        ["Ok", "Ok", "Ok", "Ok"],
    )


@case("history_restore_rejections")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    return Plan(
        [
            restore("zz", "a-rev-1"),
            restore("a", "zz"),
            restore("a", "b-rev-1"),
            restore("a", "a-rev-4"),
        ],
        [
            "NotFound:활성 카드",
            "NotFound:리비전",
            "Invalid:다른 카드",
            "Invalid:현재 리비전",
        ],
    )


@case("history_restore_trashed_card")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    seed.soft_delete("a")
    return Plan([restore("a", "a-rev-1"), check_invariant("a")], ["NotFound:활성 카드", "Ok"])


@case("history_restore_target_hash_corrupt")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    seed.sql("UPDATE card_revisions SET body_hash = 'broken' WHERE id = 'a-rev-2'")
    return Plan([restore("a", "a-rev-2")], ["Failed:해시가 일치하지"])


@case("history_null_current_revision")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    seed.sql("UPDATE cards SET current_revision_id = NULL WHERE id = 'a'")
    return Plan(
        [restore("a", "a-rev-1"), check_invariant("a")],
        ["Failed:현재 리비전이 없습니다", "Failed:현재 리비전이 없습니다"],
    )


@case("history_broken_revision_link")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    seed.drop_triggers("cards_current_revision_update")
    seed.sql("UPDATE cards SET current_revision_id = 'b-rev-1' WHERE id = 'a'")
    return Plan(
        [restore("a", "a-rev-1"), check_invariant("a")],
        ["Failed:연결이 올바르지", "Failed:연결이 올바르지"],
    )


def mismatch_case(statement: str) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        history_seed(seed)
        seed.drop_triggers("cards_current_revision_update", "card_revisions_current_update")
        seed.sql(statement)
        return Plan(
            [restore("a", "a-rev-1"), check_invariant("a")],
            ["Failed:본문·해시", "Failed:본문·해시"],
        )

    return build


for _name, _statement in (
    ("card_body", "UPDATE cards SET body = '손상' WHERE id = 'a'"),
    ("card_hash", "UPDATE cards SET body_hash = 'x' WHERE id = 'a'"),
):
    CASES.append((f"history_mismatch_{_name}", mismatch_case(_statement)))


@case("history_mismatch_stored_hashes_agree_but_wrong")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    seed.drop_triggers("cards_current_revision_update", "card_revisions_current_update")
    seed.sql("UPDATE cards SET body_hash = 'x' WHERE id = 'a'")
    seed.sql("UPDATE card_revisions SET body_hash = 'x' WHERE id = 'a-rev-4'")
    return Plan([check_invariant("a")], ["Failed:본문·해시"])


def race_save(card_id: str, parent: str) -> str:
    body = "경쟁 저장 😀"
    digest = text_hash(body)
    return (
        "BEGIN IMMEDIATE;\n"
        "INSERT INTO edit_events(event_id, operation_id, document_id, card_id, event_type,"
        " source, occurred_at_us, details_json) VALUES ('race-event', NULL, 'doc',"
        f" {sql_text(card_id)}, 'update', 'edit', 10000, '{{}}');\n"
        "INSERT INTO card_revisions(id, card_id, event_seq, parent_revision_id, body,"
        " body_hash, source, created_at_us) VALUES ('race-rev',"
        f" {sql_text(card_id)}, last_insert_rowid(), {sql_text(parent)}, {sql_text(body)},"
        f" '{digest}', 'edit', 10000);\n"
        f"UPDATE cards SET body = {sql_text(body)}, body_hash = '{digest}',"
        " current_revision_id = 'race-rev', updated_at_us = 10000"
        f" WHERE id = {sql_text(card_id)};\n"
        "COMMIT;\n"
    )


@case("history_restore_race_save")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    return Plan([restore("a", "a-rev-1")], ["Conflict:복구 기준"], race_save("a", "a-rev-4"))


@case("history_restore_race_trash")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    return Plan(
        [restore("a", "a-rev-1")],
        ["NotFound:활성 카드"],
        "UPDATE cards SET deleted_at_us = 7 WHERE id = 'a';",
    )


@case("history_restore_race_target_hash")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    return Plan(
        [restore("a", "a-rev-1")],
        ["Failed:해시가 일치하지"],
        "UPDATE card_revisions SET body_hash = 'broken' WHERE id = 'a-rev-1';",
    )


@case("history_restore_post_commit_invariant")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    seed.sql(
        "CREATE TRIGGER break_after_touch AFTER UPDATE ON documents BEGIN"
        " UPDATE cards SET current_revision_id = NULL WHERE id = 'a'; END"
    )
    return Plan([restore("a", "a-rev-1")], ["Failed:현재 리비전이 없습니다"])


@case("history_restore_post_commit_card_gone")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    # 커밋 뒤 확인에서 카드가 사라진 상태는 카드 id 를 바꾸는 트리거로만 만든다.
    seed.drop_triggers(
        "cards_current_revision_update",
        "card_revisions_parent_update",
        "card_revisions_current_update",
    )
    seed.sql(
        "CREATE TRIGGER move_card AFTER UPDATE ON documents BEGIN"
        " UPDATE cards SET id = 'moved' WHERE id = 'a';"
        " UPDATE card_revisions SET card_id = 'moved' WHERE card_id = 'a';"
        " UPDATE edit_events SET card_id = 'moved' WHERE card_id = 'a'; END"
    )
    return Plan([restore("a", "a-rev-1")], ["NotFound:존재하지 않는 카드"])


@case("history_restore_nested")
def _(seed: Seed) -> Plan:
    history_seed(seed)
    return Plan([restore("a", "a-rev-1", nested=True)], ["Failed:중첩"])


for _name, _event, _table in (
    ("first", "BEFORE INSERT", "edit_events"),
    ("middle", "BEFORE INSERT", "card_revisions"),
    ("cards", "BEFORE UPDATE", "cards"),
    ("last", "BEFORE UPDATE", "documents"),
):

    def _restore_fail(
        seed: Seed, name: str = _name, event: str = _event, table: str = _table
    ) -> Plan:
        history_seed(seed)
        seed.fail_on(f"fail_{name}", event, table)
        return Plan([restore("a", "a-rev-1")], [f"Failed:fail_{name}"])

    CASES.append((f"history_restore_fail_{_name}", _restore_fail))


# --- 카드 휴지통 복구 -------------------------------------------------------------------------
def row_cards(seed: Seed, names: str = "abc") -> None:
    seed.doc()
    for index, name in enumerate(names, start=1):
        seed.card(name, f"카드 {name}", index * 1_024)


def restore_case(
    deletes: str, restores: str, names: str = "abc", expect: str = "Ok"
) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        row_cards(seed, names)
        for name in deletes:
            seed.soft_delete(name)
        return Plan(
            [card_restore(name) for name in restores],
            [expect] * len(restores),
        )

    return build


for _name, _deletes, _restores, _names in (
    ("both_neighbors", "b", "b", "abc"),
    ("right_gone", "bc", "b", "abcd"),
    ("left_gone", "ba", "b", "abc"),
    ("both_gone", "bac", "b", "abcd"),
    ("both_gone_no_others", "bac", "b", "abc"),
    ("only_card", "a", "a", "a"),
    ("was_first", "a", "a", "abc"),
    ("was_last", "c", "c", "abc"),
    ("restore_all_reverse", "abc", "cba", "abc"),
    ("restore_all_forward", "abc", "abc", "abc"),
):
    CASES.append((f"card_restore_{_name}", restore_case(_deletes, _restores, _names)))


@case("card_restore_after_left_not_end")
def _(seed: Seed) -> Plan:
    row_cards(seed, "ab")
    seed.soft_delete("b")
    seed.card("d", "나중 카드", 4_096)
    return Plan([card_restore("b")], ["Ok"])


@case("card_restore_before_right_after_new_front")
def _(seed: Seed) -> Plan:
    row_cards(seed, "ab")
    seed.soft_delete("a")
    seed.card("d", "앞 카드", 512)
    return Plan([card_restore("a")], ["Ok"])


def details_case(details: str | None, branch: str) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        row_cards(seed, "abc")
        seed.soft_delete("b")
        if details is None:
            seed.sql("DELETE FROM edit_events WHERE card_id = 'b' AND event_type = 'delete'")
        else:
            seed.sql(
                "UPDATE edit_events SET details_json = ? WHERE card_id = 'b'"
                " AND event_type = 'delete'",
                details,
            )
        return Plan([card_restore("b")], [branch])

    return build


for _name, _details, _branch in (
    ("no_event", None, "Ok"),
    ("not_json", "{oops", "Invalid"),
    ("trailing", "{} {}", "Invalid"),
    ("array", "[1, 2]", "Failed"),
    ("null", "null", "Failed"),
    ("string", '"x"', "Failed"),
    ("number", "5", "Failed"),
    ("empty_object", "{}", "Ok"),
    (
        "non_string_neighbors",
        '{"left_neighbor_id": [[1, {"a": 1.50, "b": []}], {}], "right_neighbor_id": 1.50}',
        "Ok",
    ),
    (
        "number_neighbors",
        '{"left_neighbor_id": 123456789012345678901234567890, "right_neighbor_id": 1E400}',
        "Ok",
    ),
    (
        "bool_and_float_neighbors",
        '{"left_neighbor_id": true, "right_neighbor_id": -0.0}',
        "Ok",
    ),
    (
        "object_dup_keys",
        '{"left_neighbor_id": {"z": 1, "y": 1e16, "z": 1.5e-7}, "right_neighbor_id": null}',
        "Ok",
    ),
    (
        "unicode_neighbors",
        r'{"left_neighbor_id": "\u00e9 \ud83d\ude00 \/ \" \\ \u0001 \u007f",'
        r' "right_neighbor_id": "없는 카드"}',
        "Ok",
    ),
    ("dup_top_keys", '{"right_neighbor_id": "zz", "right_neighbor_id": "a"}', "Ok"),
    ("self_neighbors", '{"left_neighbor_id": "b", "right_neighbor_id": "b"}', "Ok"),
    ("string_right_nonstring_left", '{"right_neighbor_id": "c", "left_neighbor_id": 3}', "Ok"),
    ("only_left", '{"left_neighbor_id": "a"}', "Ok"),
    ("only_right", '{"right_neighbor_id": "a"}', "Ok"),
):
    CASES.append((f"card_restore_details_{_name}", details_case(_details, _branch)))


@case("card_restore_latest_delete_event_wins")
def _(seed: Seed) -> Plan:
    row_cards(seed, "abc")
    seed.soft_delete("b")
    seed.sql("UPDATE cards SET deleted_at_us = NULL WHERE id = 'b'")
    seed.soft_delete("b")
    seed.sql(
        'UPDATE edit_events SET details_json = \'{"right_neighbor_id": "a"}\' WHERE event_seq ='
        " (SELECT MIN(event_seq) FROM edit_events WHERE card_id = 'b' AND event_type = 'delete')"
    )
    return Plan([card_restore("b")], ["Ok"])


def rebalance_case(
    deleted: str, positions: dict[str, int], branch: str = "Ok"
) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        row_cards(seed, "abcd")
        seed.soft_delete(deleted)
        for name, position in positions.items():
            seed.sql("UPDATE cards SET position_key = ? WHERE id = ?", position, name)
        return Plan([card_restore(deleted)], [branch])

    return build


CASES.append(("card_restore_rebalance_middle", rebalance_case("b", {"a": 1, "c": 2, "d": 3})))
CASES.append(("card_restore_rebalance_front", rebalance_case("a", {"b": 1, "c": 2, "d": 3})))
CASES.append(("card_restore_rebalance_negative", rebalance_case("a", {"b": -5, "c": -4, "d": 100})))


@case("card_restore_rebalance_neighbor_without_revision")
def _(seed: Seed) -> Plan:
    row_cards(seed, "abc")
    seed.soft_delete("a")
    seed.sql("UPDATE cards SET position_key = 1 WHERE id = 'b'")
    seed.sql("UPDATE cards SET position_key = 2 WHERE id = 'c'")
    seed.sql("UPDATE cards SET current_revision_id = NULL WHERE id = 'c'")
    return Plan([card_restore("a")], ["Failed:현재 리비전이 없습니다"])


@case("card_restore_keeps_later_document_time")
def _(seed: Seed) -> Plan:
    seed.doc(updated=CLOCK_BASE * 3)
    seed.card("a", "A", 1_024)
    seed.soft_delete("a")
    return Plan([card_restore("a")], ["Ok"])


@case("card_restore_rejections")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    return Plan(
        [card_restore("a"), card_restore("zz")],
        ["NotFound:휴지통 카드가 아닙니다", "NotFound:휴지통 카드가 아닙니다"],
    )


@case("card_restore_null_revision")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    seed.soft_delete("b")
    seed.sql("UPDATE cards SET current_revision_id = NULL WHERE id = 'b'")
    return Plan([card_restore("b")], ["Failed:현재 리비전이 없습니다"])


@case("card_restore_race_revision")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    seed.soft_delete("b")
    return Plan(
        [card_restore("b")],
        ["Conflict:휴지통 복구 기준"],
        race_save("b", "b-rev-1"),
    )


@case("card_restore_race_untrash")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    seed.soft_delete("b")
    return Plan(
        [card_restore("b")],
        ["NotFound:휴지통 카드가 아닙니다"],
        "UPDATE cards SET deleted_at_us = NULL WHERE id = 'b';",
    )


@case("card_restore_nested")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    seed.soft_delete("b")
    return Plan([card_restore("b", nested=True)], ["Failed:중첩"])


for _name, _event, _table, _rebalance in (
    ("first", "BEFORE INSERT", "edit_events", False),
    ("middle", "BEFORE UPDATE", "cards", False),
    ("last", "BEFORE UPDATE", "documents", False),
    ("rebalance_first", "BEFORE UPDATE OF position_key", "cards", True),
    ("rebalance_last", "BEFORE UPDATE", "documents", True),
):

    def _card_restore_fail(
        seed: Seed,
        name: str = _name,
        event: str = _event,
        table: str = _table,
        rebalance: bool = _rebalance,
    ) -> Plan:
        row_cards(seed, "abc")
        seed.soft_delete("a")
        if rebalance:
            seed.sql("UPDATE cards SET position_key = 1 WHERE id = 'b'")
            seed.sql("UPDATE cards SET position_key = 2 WHERE id = 'c'")
        seed.fail_on(f"fail_{name}", event, table)
        return Plan([card_restore("a")], [f"Failed:fail_{name}"])

    CASES.append((f"card_restore_fail_{_name}", _card_restore_fail))


# --- 카드 이동·삭제 ---------------------------------------------------------------------------
@case("card_move_basic")
def _(seed: Seed) -> Plan:
    row_cards(seed, "abcd")
    return Plan(
        [
            card_move("a"),
            card_move("d", "b"),
            card_move("a"),
            card_move("c", "c"),
            card_move("c", "zz"),
            card_move("zz"),
        ],
        ["Ok", "Ok", "Ok", "Ok", "NotFound", "NotFound"],
    )


@case("card_move_rebalance")
def _(seed: Seed) -> Plan:
    row_cards(seed, "abc")
    seed.sql("UPDATE cards SET position_key = 1 WHERE id = 'a'")
    seed.sql("UPDATE cards SET position_key = 2 WHERE id = 'b'")
    return Plan([card_move("c", "b")], ["Ok"])


@case("card_move_null_revision")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    seed.sql("UPDATE cards SET current_revision_id = NULL WHERE id = 'b'")
    return Plan(
        [card_move("b"), card_move("b", "b"), card_move("b", "a")],
        ["Failed:현재 리비전이 없습니다"] * 3,
    )


@case("card_move_race_save")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    return Plan([card_move("b", "a")], ["Conflict:이동 기준"], race_save("b", "b-rev-1"))


@case("card_move_nested")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    return Plan([card_move("c", "a", nested=True)], ["Failed:중첩"])


@case("card_delete_basic")
def _(seed: Seed) -> Plan:
    row_cards(seed, "abcd")
    return Plan(
        [
            card_delete("b"),
            card_delete("a", "a-rev-1"),
            card_delete("d"),
            card_delete("c"),
            card_delete("c"),
            card_delete("zz"),
        ],
        ["Ok", "Ok", "Ok", "Ok", "NotFound", "NotFound"],
    )


@case("card_delete_require_empty")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    seed.revise("b", " \t\u3000\u00a0\n\u2028\x1c ", "b-rev-2")
    seed.revise("c", "\u200b", "c-rev-2")
    return Plan(
        [
            card_delete("a", "a-rev-1", True),
            card_delete("b", "b-rev-2", True),
            card_delete("c", None, True),
        ],
        ["Conflict:본문이 비어 있지", "Ok", "Conflict:본문이 비어 있지"],
    )


@case("card_delete_revision_mismatch")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    return Plan(
        [card_delete("a", "옛-리비전"), card_delete("a", "b-rev-1", True)],
        ["Conflict:삭제 기준 리비전", "Conflict:삭제 기준 리비전"],
    )


@case("card_delete_null_revision")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    seed.sql("UPDATE cards SET current_revision_id = NULL WHERE id = 'b'")
    return Plan(
        [card_delete("b"), card_delete("b", "b-rev-1"), card_delete("b", "b-rev-1", True)],
        ["Failed:현재 리비전이 없습니다", "Conflict:삭제 기준", "Conflict:삭제 기준"],
    )


@case("card_delete_race_save")
def _(seed: Seed) -> Plan:
    row_cards(seed)
    return Plan([card_delete("b")], ["Conflict:삭제 기준 리비전"], race_save("b", "b-rev-1"))


@case("card_delete_then_restore")
def _(seed: Seed) -> Plan:
    row_cards(seed, "abc")
    return Plan(
        [card_delete("b"), card_restore("b"), card_delete("a"), card_restore("a")],
        ["Ok"] * 4,
    )


# --- 문서 생성 --------------------------------------------------------------------------------
def title_case(titles: list[str], states: dict[str, str] | None = None) -> Callable[[Seed], Plan]:
    def build(seed: Seed) -> Plan:
        for index, title in enumerate(titles, start=1):
            state = (states or {}).get(title)
            seed.doc(
                f"d{index}",
                title,
                created=1_000 + index,
                archived=5 if state == "archived" else None,
                trashed=5 if state == "trashed" else None,
            )
        return Plan(
            [next_title(), create_document(), next_title(), create_document(), next_title()],
            ["Ok"] * 5,
        )

    return build


for _name, _titles, _states in (
    ("empty_db", [], None),
    ("gap", ["새 문서", "새 문서 3"], None),
    ("only_suffix", ["새 문서 2"], None),
    ("long_run", ["새 문서", "새 문서 2", "새 문서 3", "새 문서 5"], None),
    ("archived_trashed", ["새 문서", "새 문서 2"], {"새 문서": "archived", "새 문서 2": "trashed"}),
    ("near_misses", ["새 문서 ", " 새 문서", "새 문서  2", "새 문서 02", "새 문서 1"], None),
    ("duplicates", ["새 문서", "새 문서"], None),
):
    CASES.append((f"document_title_{_name}", title_case(_titles, _states)))


@case("document_create_titles")
def _(seed: Seed) -> Plan:
    seed.doc()
    return Plan(
        [
            create_document("\u3000\u00a0\u2003 제목 \x1c\x1f\u2028\u205f\u202f\u1680\x85\n"),
            create_document("\u200b제목\ufeff"),
            create_document(' 가운데\t\n"q" \\ 😀 \x01 '),
            create_document("새 문서"),
            create_document(),
        ],
        ["Ok"] * 5,
    )


@case("document_create_blank_titles")
def _(seed: Seed) -> Plan:
    seed.doc()
    return Plan(
        [
            create_document(""),
            create_document("\u3000 \t\n\r\x0b\x0c\x1c\x1d\x1e\x1f\x85\u00a0\u2028\u2029"),
            next_title(),
        ],
        ["Invalid:비어 있을 수", "Invalid:비어 있을 수", "Ok"],
    )


@case("document_create_nested")
def _(seed: Seed) -> Plan:
    seed.doc()
    return Plan(
        [create_document("중첩 안", nested=True), create_document(nested=True), create_document()],
        ["Ok", "Ok", "Ok"],
    )


@case("document_create_fail_insert")
def _(seed: Seed) -> Plan:
    seed.doc()
    seed.fail_on("fail_insert", "BEFORE INSERT", "documents")
    return Plan([create_document("x")], ["Failed:fail_insert"])


# ---------------------------------------------------------------------------------------------
# 파이썬 원본 실행
# ---------------------------------------------------------------------------------------------
def classify(error: BaseException) -> str:
    if isinstance(error, KeyError):
        return "NotFound"
    if isinstance(error, CardCompareAndSwapError):
        return "Conflict"
    if isinstance(error, ValueError):
        return "Invalid"
    return "Failed"


def is_internal(error: BaseException, message: str) -> bool:
    internal_types = (
        json.JSONDecodeError,
        AttributeError,
        TypeError,
        RecursionError,
        OverflowError,
        UnicodeError,
    )
    if isinstance(error, internal_types):
        return True
    # 원본이 만든 문구는 전부 한국어다. 한글이 없는 ValueError 는 파이썬 내부 문구다.
    return isinstance(error, ValueError) and not any("가" <= ch <= "힣" for ch in message)


def card_line(card: Card) -> str:
    return "\t".join(
        [
            "card",
            enc(card.id),
            enc(card.document_id),
            enc(card.operation_id),
            str(card.position_key),
            str(card.capture_seq),
            str(card.created_at_us),
            str(card.updated_at_us),
            card.source.value,
            enc(card.body),
            enc(card.body_hash),
            opt_text(card.current_revision_id),
            opt_int(card.deleted_at_us),
        ]
    )


def revision_line(revision: CardRevision) -> str:
    return "\t".join(
        [
            "revision",
            enc(revision.id),
            enc(revision.card_id),
            str(revision.event_seq),
            opt_text(revision.parent_revision_id),
            enc(revision.body),
            enc(revision.body_hash),
            revision.source.value,
            str(revision.created_at_us),
        ]
    )


def event_line(event: EditEvent) -> str:
    return "\t".join(
        [
            "event",
            opt_int(event.event_seq),
            enc(event.event_id),
            opt_text(event.operation_id),
            enc(event.document_id),
            opt_text(event.card_id),
            event.event_type.value,
            event.source.value,
            str(event.occurred_at_us),
            enc(event.details_json),
        ]
    )


def document_line(document: Document) -> str:
    return "\t".join(
        [
            "document",
            enc(document.id),
            enc(document.title),
            str(document.created_at_us),
            str(document.updated_at_us),
            opt_int(document.archived_at_us),
            opt_int(document.trashed_at_us),
        ]
    )


@dataclass
class Services:
    repos: Repositories
    purge: PurgeService
    history: HistoryService
    card: CardService
    clock: Callable[[], int]


def invoke(services: Services, op: Op) -> list[str]:
    """파이썬 원본을 호출하고 성공 구조를 기록 줄로 돌려준다."""
    args = op.args
    if op.name in ("purge_card", "purge_document"):
        method = (
            services.purge.purge_card if op.name == "purge_card" else services.purge.purge_document
        )
        result = method(args[0], retention_days=int(args[1]))
        return [
            "\t".join(
                [
                    "purge",
                    enc(result.target_id),
                    result.target_kind,
                    str(result.purged_card_count),
                    str(result.redacted_event_count),
                    str(result.redacted_operation_count),
                ]
            )
        ]
    if op.name == "history_restore":
        restored = services.history.restore(args[0], args[1])
        return [
            card_line(restored.card),
            event_line(restored.event),
            revision_line(restored.revision),
        ]
    if op.name == "history_list_revisions":
        revisions = services.history.list_card_revisions(args[0])
        return [f"count\t{len(revisions)}", *(revision_line(r) for r in revisions)]
    if op.name == "history_list_events":
        events = services.history.list_document_events(args[0])
        return [f"count\t{len(events)}", *(event_line(e) for e in events)]
    if op.name == "history_get_revision":
        return [revision_line(services.history.get_revision(args[0]))]
    if op.name == "history_diff":
        text_diff = services.history.diff_revisions(args[0], args[1])
        lines = [
            "\t".join(
                ["diff", enc(text_diff.before), enc(text_diff.after), str(len(text_diff.lines))]
            )
        ]
        for item in text_diff.lines:
            lines.append(
                "\t".join(
                    [
                        "line",
                        item.tag.value,
                        opt_int(item.before_line_number),
                        opt_int(item.after_line_number),
                        enc(item.before),
                        enc(item.after),
                        str(len(item.characters)),
                    ]
                )
            )
            lines.extend(
                "\t".join(["char", c.tag.value, enc(c.before), enc(c.after)])
                for c in item.characters
            )
        return lines
    if op.name == "history_assert":
        services.history.assert_card_revision_invariant(args[0])
        return []
    if op.name == "document_next_title":
        return ["title\t" + enc(document_module.next_default_title(services.repos))]
    if op.name == "document_create":
        document = document_module.create_document(
            services.repos, args[1] if args[0] == "1" else None, clock_us=services.clock
        )
        return [document_line(document)]
    if op.name == "card_restore":
        return [card_line(services.card.restore_card(args[0]))]
    if op.name == "card_move":
        return [
            card_line(
                services.card.move_card(args[0], before_card_id=args[2] if args[1] == "1" else None)
            )
        ]
    if op.name == "card_soft_delete":
        return [
            card_line(
                services.card.soft_delete(
                    args[0],
                    expected_revision_id=args[2] if args[1] == "1" else None,
                    require_empty_body=args[3] == "1",
                )
            )
        ]
    raise AssertionError(f"알 수 없는 호출: {op.name}")


@dataclass
class Outcome:
    log: list[str] = field(default_factory=list)
    # 호출별 (갈래, 원본 사유). 시드가 의도한 갈래에 닿았는지 확인하는 데만 쓴다.
    results: list[tuple[str, str]] = field(default_factory=list)
    clock_calls: int = 0


def run_race(path: Path, script: str) -> None:
    connection = sqlite3.connect(path, isolation_level=None)
    try:
        connection.execute("PRAGMA foreign_keys = ON")
        connection.executescript(script)
    finally:
        connection.close()


def run_python(path: Path, ops: list[Op], race: str | None) -> Outcome:
    outcome = Outcome()
    ids_issued = 0

    def clock() -> int:
        outcome.clock_calls += 1
        outcome.log.append(f"clock {outcome.clock_calls}")
        if outcome.clock_calls == 1 and race is not None:
            run_race(path, race)
        return CLOCK_BASE + outcome.clock_calls * CLOCK_STEP

    def new_id() -> str:
        nonlocal ids_issued
        ids_issued += 1
        outcome.log.append(f"id {ids_issued}")
        return f"gen-{ids_issued}"

    database = Database(path)
    original_uuid = document_module.uuid
    # 문서 서비스는 식별자 주입 인자가 없어 모듈 수준에서 바꾼다.
    document_module.uuid = SimpleNamespace(uuid4=new_id)
    try:
        repos = Repositories(database)
        services = Services(
            repos=repos,
            purge=PurgeService(database, repos, clock=clock),
            history=HistoryService(database, repos, clock=clock, id_factory=new_id),
            card=CardService(database, repos, clock=clock, id_factory=new_id),
            clock=clock,
        )
        connection = database.connection
        for index, op in enumerate(ops):
            outcome.log.append(f"call\t{index}\t{op.name}")
            if op.nested:
                connection.execute("BEGIN IMMEDIATE")
            try:
                body = invoke(services, op)
            except Exception as error:  # 원본 예외를 계약의 갈래로 사상한다.
                branch = classify(error)
                message = str(error.args[0]) if error.args else ""
                if is_internal(error, message):
                    reason = INTERNAL
                elif op.name in ("card_move", "card_soft_delete") and not (
                    branch == "Conflict" or message.startswith(NULL_REVISION_PREFIX)
                ):
                    # 계약 §1-5: 두 함수의 그 밖의 갈래는 이식본 사유를 정하지 않는다.
                    reason = UNTOUCHED
                else:
                    reason = enc(message)
                outcome.log.append(f"result\t{branch}")
                outcome.log.append(f"reason={reason}")
                outcome.results.append((branch, message))
            else:
                outcome.log.append("result\tOk")
                outcome.log.extend(body)
                outcome.results.append(("Ok", ""))
            finally:
                if op.nested and connection.in_transaction:
                    connection.execute("ROLLBACK")
        outcome.log.append(f"end\t{len(ops)}")
    finally:
        document_module.uuid = original_uuid
        database.close()
    return outcome


def checkpoint(path: Path) -> None:
    connection = sqlite3.connect(path)
    try:
        connection.execute("PRAGMA wal_checkpoint(TRUNCATE)")
    finally:
        connection.close()
    wal = path.with_name(path.name + "-wal")
    if wal.exists() and wal.stat().st_size > 0:
        raise RuntimeError(f"WAL 이 비워지지 않았습니다: {wal}")


def write_text(path: Path, text: str) -> None:
    path.write_text(text, encoding="utf-8", newline="\n")


def require_fresh_directory(work: Path) -> None:
    if work.exists() and (not work.is_dir() or any(work.iterdir())):
        print(f"작업 폴더가 비어 있지 않아 거절합니다: {work}", file=sys.stderr)
        raise SystemExit(2)
    work.mkdir(parents=True, exist_ok=True)


def prepare(work: Path, selected: list[str] | None = None) -> int:
    require_fresh_directory(work)
    names = [name for name, _ in CASES]
    duplicates = [name for name, count in Counter(names).items() if count > 1]
    if duplicates:
        print(f"사례 이름 중복: {duplicates}", file=sys.stderr)
        return 2
    problems: list[str] = []
    written: list[str] = []
    for name, build in CASES:
        if selected is not None and name not in selected:
            continue
        case_dir = work / name
        case_dir.mkdir()
        seed = Seed(case_dir / "seed.db")
        try:
            plan = build(seed)
        finally:
            seed.close()
        checkpoint(case_dir / "seed.db")
        write_text(case_dir / "ops.txt", "".join(op.line() + "\n" for op in plan.ops))
        if plan.race is not None:
            write_text(case_dir / "race.sql", plan.race)
        shutil.copyfile(case_dir / "seed.db", case_dir / "python.db")
        outcome = run_python(case_dir / "python.db", plan.ops, plan.race)
        checkpoint(case_dir / "python.db")
        write_text(case_dir / "python.log", "".join(line + "\n" for line in outcome.log))
        written.append(name)

        if plan.race is not None and outcome.clock_calls == 0:
            problems.append(f"{name}: 경쟁 스크립트가 실행되지 않았습니다.")
        if len(plan.expect) != len(outcome.results):
            problems.append(f"{name}: 기대 {len(plan.expect)}건, 실행 {len(outcome.results)}건")
        for index, (expected, (branch, message)) in enumerate(
            zip(plan.expect, outcome.results, strict=False)
        ):
            wanted_branch, _, wanted_text = expected.partition(":")
            if branch != wanted_branch or wanted_text not in message:
                problems.append(
                    f"{name} 호출 {index}: 기대 {expected!r}, 실제 {branch}:{message!r}"
                )
    write_text(work / "cases.txt", "".join(name + "\n" for name in written))
    for problem in problems:
        print(problem, file=sys.stderr)
    calls = sum(
        len((work / name / "ops.txt").read_text(encoding="utf-8").splitlines()) for name in written
    )
    print(f"prepare: 사례 {len(written)}건, 호출 {calls}건, 기대 갈래 불일치 {len(problems)}건")
    if not written:
        return 1
    return 1 if problems else 0


# ---------------------------------------------------------------------------------------------
# 대조
# ---------------------------------------------------------------------------------------------
def dump_database(path: Path) -> tuple[dict[str, list[tuple[object, ...]]], dict[str, list]]:
    connection = sqlite3.connect(path)
    connection.text_factory = bytes
    try:
        tables = [
            row[0].decode("utf-8")
            for row in connection.execute(
                "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY name"
            )
        ]
        rows: dict[str, list[tuple[object, ...]]] = {}
        for table in tables:
            columns = [
                row[1].decode("utf-8")
                for row in connection.execute(f'PRAGMA table_info("{table}")')
            ]
            selection = ", ".join(f'typeof("{c}"), "{c}"' for c in columns)
            rows[table] = sorted(
                (tuple(row) for row in connection.execute(f'SELECT {selection} FROM "{table}"')),
                key=repr,
            )
        checks = {
            "foreign_key_check": sorted(
                connection.execute("PRAGMA foreign_key_check").fetchall(), key=repr
            ),
            "integrity_check": connection.execute("PRAGMA integrity_check").fetchall(),
        }
    finally:
        connection.close()
    return rows, checks


CONTRACT_REASONS = tuple(
    f"reason={enc(text)}".encode()
    for text in ("JSON 해석에 실패했습니다: ", "사건 상세가 객체가 아닙니다: ")
)


@dataclass
class Tally:
    calls: int = 0
    rows: int = 0
    internal: int = 0
    untouched: int = 0


def compare_logs(name: str, python_log: Path, native_log: Path, tally: Tally) -> list[str]:
    expected = python_log.read_bytes().split(b"\n")
    actual = native_log.read_bytes().split(b"\n")
    problems: list[str] = []
    call = "?"
    for index in range(max(len(expected), len(actual))):
        left = expected[index] if index < len(expected) else None
        right = actual[index] if index < len(actual) else None
        if left is not None and left.startswith(b"call\t"):
            call = left.decode("ascii", "replace").replace("\t", " ")
            tally.calls += 1
        if left in (f"reason={INTERNAL}".encode(), f"reason={UNTOUCHED}".encode()):
            if left.endswith(UNTOUCHED.encode()):
                if right is not None and right.startswith(b"reason="):
                    tally.untouched += 1
                    continue
            # 파이썬 내부 문구와는 비교할 수 없지만 이식본 사유는 계약이 정한 두 문구여야 한다.
            elif right is not None and right.startswith(CONTRACT_REASONS):
                tally.internal += 1
                continue
        if left != right:
            problems.append(f"{name} 기록 {index + 1}행({call}): python={left!r} native={right!r}")
    return problems


def compare_databases(name: str, python_db: Path, native_db: Path, tally: Tally) -> list[str]:
    try:
        expected_rows, expected_checks = dump_database(python_db)
        actual_rows, actual_checks = dump_database(native_db)
    except sqlite3.Error as error:
        return [f"{name}: 디비 읽기 실패: {error}"]
    problems: list[str] = []
    for table in sorted(set(expected_rows) | set(actual_rows)):
        left = expected_rows.get(table)
        right = actual_rows.get(table)
        if left is None or right is None:
            problems.append(
                f"{name} 테이블 {table}: python={'있음' if left is not None else '없음'}"
                f" native={'있음' if right is not None else '없음'}"
            )
            continue
        tally.rows += len(left)
        only_left = Counter(left) - Counter(right)
        only_right = Counter(right) - Counter(left)
        for row in only_left.elements():
            problems.append(f"{name} 테이블 {table}: python 에만 있는 행 {row!r}"[:600])
        for row in only_right.elements():
            problems.append(f"{name} 테이블 {table}: native 에만 있는 행 {row!r}"[:600])
    for check in expected_checks:
        if expected_checks[check] != actual_checks[check]:
            problems.append(
                f"{name} {check}: python={expected_checks[check]!r} native={actual_checks[check]!r}"
            )
    if actual_checks["integrity_check"] != [(b"ok",)]:
        problems.append(f"{name} integrity_check 실패: {actual_checks['integrity_check']!r}")
    return problems


def read_names(path: Path) -> list[str] | None:
    if not path.is_file():
        return None
    return [line for line in path.read_text(encoding="utf-8").splitlines() if line]


def compare(work: Path, *, quiet: bool = False) -> int:
    def say(text: str) -> None:
        if not quiet:
            print(text)

    names = read_names(work / "cases.txt")
    native_names = read_names(work / "native_cases.txt")
    if not names:
        say("사례 목록이 없거나 0건입니다.")
        return 1
    if native_names is None:
        say("네이티브 사례 목록(native_cases.txt)이 없습니다.")
        return 1
    if native_names != names:
        say(f"사례 수·목록 불일치: python {len(names)}건, native {len(native_names)}건")
        return 1
    tally = Tally()
    failed_cases = 0
    total_problems = 0
    for name in names:
        case_dir = work / name
        missing = [
            f
            for f in ("python.db", "python.log", "native.db", "native.log")
            if not (case_dir / f).is_file()
        ]
        if missing:
            problems = [f"{name}: 산출 누락 {missing}"]
        else:
            problems = compare_logs(name, case_dir / "python.log", case_dir / "native.log", tally)
            problems += compare_databases(
                name, case_dir / "python.db", case_dir / "native.db", tally
            )
        if problems:
            failed_cases += 1
            total_problems += len(problems)
            for problem in problems[:MAX_REPORTED]:
                say(problem)
            if len(problems) > MAX_REPORTED:
                say(f"{name}: ... 외 {len(problems) - MAX_REPORTED}건")
    say(
        f"compare: 사례 {len(names)}건, 호출 {tally.calls}건, 비교 행 {tally.rows}건,"
        f" 사유 대조 제외 internal={tally.internal} untouched={tally.untouched},"
        f" 불일치 사례 {failed_cases}건, 불일치 {total_problems}건"
    )
    return 1 if failed_cases else 0


def run(exe: Path, work: Path) -> int:
    if not exe.is_file():
        print(f"실행 파일이 없습니다: {exe}", file=sys.stderr)
        return 2
    status = prepare(work)
    if status:
        return status
    temporary = work / "tmp"
    temporary.mkdir()
    environment = dict(os.environ)
    environment.update({ENV_DIR: str(work), "TMP": str(temporary), "TEMP": str(temporary)})
    completed = subprocess.run(
        [str(exe.resolve()), TEST_TAG],
        env=environment,
        cwd=temporary,
        capture_output=True,
        timeout=600,
        check=False,
    )
    output = (completed.stdout + completed.stderr).decode("utf-8", "replace")
    print("\n".join(output.splitlines()[-40:]))
    print(f"네이티브 실행 종료코드: {completed.returncode}")
    status = compare(work)
    return 1 if completed.returncode else status


# ---------------------------------------------------------------------------------------------
# 자기시험
# ---------------------------------------------------------------------------------------------
SELF_TEST_CASES = [
    "history_restore_ok",
    "purge_card_not_trashed",
    "card_restore_details_not_json",
    "purge_card_fail_first",
]


def simulate_native(work: Path) -> None:
    """파이썬 산출을 네이티브 이름으로 복사한다(비교기 자신을 시험하는 용도)."""
    names = read_names(work / "cases.txt") or []
    for name in names:
        shutil.copyfile(work / name / "python.db", work / name / "native.db")
        log = (work / name / "python.log").read_text(encoding="utf-8")
        contract_reason = CONTRACT_REASONS[0].decode()
        write_text(work / name / "native.log", log.replace(f"reason={INTERNAL}", contract_reason))
    write_text(work / "native_cases.txt", "".join(name + "\n" for name in names))


def edit_database(path: Path, statement: str) -> None:
    connection = sqlite3.connect(path, isolation_level=None)
    try:
        cursor = connection.execute(statement)
        if cursor.rowcount < 1:
            raise RuntimeError(f"자기시험 변형이 행을 바꾸지 못했습니다: {statement}")
    finally:
        connection.close()


def edit_log(path: Path, change: Callable[[list[str]], list[str]]) -> None:
    before = path.read_text(encoding="utf-8").split("\n")
    after = change(list(before))
    if before == after:
        raise RuntimeError(f"자기시험 변형이 기록을 바꾸지 못했습니다: {path}")
    write_text(path, "\n".join(after))


def change_reason(lines: list[str]) -> list[str]:
    for index, line in enumerate(lines):
        if line.startswith("reason=") and "<" not in line:
            lines[index] = line + "x"
            break
    return lines


def drop_reason(lines: list[str]) -> list[str]:
    return ["reason=" if line.startswith("reason=") else line for line in lines]


def swap_clock_and_id(lines: list[str]) -> list[str]:
    for index in range(len(lines) - 1):
        if lines[index].startswith("clock ") and lines[index + 1].startswith("id "):
            lines[index], lines[index + 1] = lines[index + 1], lines[index]
            break
    return lines


def empty_case_lists(work: Path) -> None:
    write_text(work / "cases.txt", "")
    write_text(work / "native_cases.txt", "")


def self_test() -> int:
    mutations: dict[str, Callable[[Path], None]] = {
        "changed_row": lambda w: edit_database(
            w / "history_restore_ok" / "native.db",
            "UPDATE documents SET updated_at_us = updated_at_us + 1",
        ),
        "changed_value_type": lambda w: edit_database(
            w / "history_restore_ok" / "native.db",
            "UPDATE documents SET title = CAST(title AS BLOB)",
        ),
        "missing_table_row": lambda w: edit_database(
            w / "purge_card_not_trashed" / "native.db", "DELETE FROM schema_version"
        ),
        "changed_reason": lambda w: edit_log(
            w / "purge_card_not_trashed" / "native.log", change_reason
        ),
        "dropped_json_reason": lambda w: edit_log(
            w / "card_restore_details_not_json" / "native.log", drop_reason
        ),
        "dropped_sqlite_reason": lambda w: edit_log(
            w / "purge_card_fail_first" / "native.log", drop_reason
        ),
        "changed_clock_order": lambda w: edit_log(
            w / "history_restore_ok" / "native.log", swap_clock_and_id
        ),
        "missing_native_log": lambda w: (w / "history_restore_ok" / "native.log").unlink(),
        "missing_native_db": lambda w: (w / "history_restore_ok" / "native.db").unlink(),
        "case_count": lambda w: write_text(w / "native_cases.txt", "history_restore_ok\n"),
        "zero_cases": empty_case_lists,
    }
    failures: list[str] = []
    with tempfile.TemporaryDirectory(prefix="noteex-store-selftest-") as temporary:
        base = Path(temporary) / "base"
        if prepare(base, SELF_TEST_CASES):
            return 1
        simulate_native(base)
        if compare(base, quiet=True) != 0:
            failures.append("baseline: 동일 산출을 차이로 판정했습니다.")
        for name, mutate in mutations.items():
            target = Path(temporary) / name
            shutil.copytree(base, target)
            mutate(target)
            detected = compare(target, quiet=True) == 1
            print(f"self-test {name}: {'검출' if detected else '미검출'}")
            if not detected:
                failures.append(f"{name}: 차이를 검출하지 못했습니다.")
    for failure in failures:
        print(failure, file=sys.stderr)
    print(f"self-test: 변형 {len(mutations)}건, 실패 {len(failures)}건")
    return 1 if failures else 0


def main() -> int:
    logging.disable(logging.CRITICAL)
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("command", nargs="?", choices=("prepare", "compare", "run"))
    parser.add_argument("--work", type=Path)
    parser.add_argument("--exe", type=Path)
    parser.add_argument("--self-test", action="store_true")
    arguments = parser.parse_args()
    if arguments.self_test:
        return self_test()
    if arguments.command is None or arguments.work is None:
        parser.error("명령과 --work 가 필요합니다.")
    work = arguments.work.resolve()
    if arguments.command == "prepare":
        return prepare(work)
    if arguments.command == "compare":
        return compare(work)
    if arguments.exe is None:
        parser.error("run 은 --exe 가 필요합니다.")
    return run(arguments.exe, work)


if __name__ == "__main__":
    sys.exit(main())
