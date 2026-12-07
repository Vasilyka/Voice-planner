"""Формат задач, общий для облачного разбора, JSON-файла и таблицы."""
from datetime import date, time
import re
from typing import Literal
from pydantic import BaseModel, ConfigDict, Field, field_validator, model_validator


def strip_duplicate_time(title, due_time):
    if not due_time or not re.fullmatch(r"\d{2}:\d{2}", due_time):
        return title
    if re.search(r"\d{1,2}:\d{2}\s*[-–—]\s*\d{1,2}:\d{2}", title):
        return title
    hour, minute = due_time.split(":")
    clock = rf"(?<![\w:])(?:{hour}|{int(hour)}):{minute}(?![\w:]|\.\w)"
    explicit = rf"\(\s*(?:(?:в|на|к)\s+)?{clock}\s*\)|\b(?:в|на|к)\s+{clock}"
    cleaned = re.sub(explicit, "", title, flags=re.IGNORECASE)
    cleaned = re.sub(rf"^\s*{clock}(?:\s*[,—–-]\s*|\s+)", "", cleaned)
    suffix = re.search(rf"(?:\s*[,—–-]\s*|\s+){clock}([.!?]?)\s*$", cleaned)
    if suffix and not re.search(r"\b(?:с|до|после|около)\s*$", cleaned[:suffix.start()], re.IGNORECASE):
        cleaned = cleaned[:suffix.start()] + suffix[1]
    if cleaned == title:
        return title
    cleaned = re.sub(r"\s+([,.;!?])", r"\1", " ".join(cleaned.split())).strip(" ,—–-")
    cleaned = re.sub(r"[,;]([.!?])$", r"\1", cleaned)
    return cleaned if cleaned.strip(" ,—–-.:;!?()") else title


class TaskDetails(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True, str_strip_whitespace=True)
    title: str = Field(min_length=1, max_length=120)
    due_date: str | None
    due_time: str | None
    priority: Literal["low", "normal", "high"]
    note: str = Field(max_length=240)

    @field_validator("due_date")
    @classmethod
    def check_date(cls, value):
        if value is not None:
            if len(value) != 10 or date.fromisoformat(value).isoformat() != value:
                raise ValueError("Нужна дата YYYY-MM-DD")
        return value

    @field_validator("due_time")
    @classmethod
    def check_time(cls, value):
        if value is not None:
            if len(value) != 5 or time.fromisoformat(value).strftime("%H:%M") != value:
                raise ValueError("Нужно время HH:MM")
        return value


class TaskDraft(TaskDetails):
    needs_clarification: bool

    @model_validator(mode="after")
    def ambiguous_time(self):
        self.title = strip_duplicate_time(self.title, self.due_time)
        if self.due_time and not self.due_date:
            self.needs_clarification = True
            self.note = (self.note + " Уточнить дату для указанного времени.").strip()[:240]
        return self


class CalendarTaskDetails(TaskDetails):
    needs_clarification: bool = False


class CalendarStatus(BaseModel):
    status: Literal["pending", "done", "deleted"]


class TaskBatch(BaseModel):
    model_config = ConfigDict(extra="forbid")
    tasks: list[TaskDraft] = Field(max_length=20)


class PlannerCommand(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True, str_strip_whitespace=True)
    action: Literal["create", "delete", "complete", "undo_last", "restore", "restore_last", "del"]
    task: TaskDraft | None
    target_title: str | None = Field(min_length=1, max_length=120)
    target_number: int | None = Field(ge=1)
    target_date: str | None
    target_time: str | None
    needs_clarification: bool
    note: str = Field(max_length=240)

    @field_validator("target_date")
    @classmethod
    def check_target_date(cls, value):
        return TaskDraft.check_date(value)

    @field_validator("target_time")
    @classmethod
    def check_target_time(cls, value):
        return TaskDraft.check_time(value)

    @model_validator(mode="after")
    def check_shape(self):
        selectors = (self.target_title, self.target_number, self.target_date, self.target_time)
        if self.action == "create":
            if self.task is None or any(value is not None for value in selectors):
                raise ValueError("Создание требует task без селекторов существующей задачи")
        elif self.task is not None:
            raise ValueError("Изменение статуса не создаёт новую задачу")
        if self.action in ("undo_last", "restore_last", "del") and any(value is not None for value in selectors):
            raise ValueError("Команда последнего дела или удаления всех не принимает селекторы")
        return self


class CommandBatch(BaseModel):
    model_config = ConfigDict(extra="forbid", strict=True)
    commands: list[PlannerCommand] = Field(max_length=20)
