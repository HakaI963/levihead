"""Shared error type for levihead command handlers."""

from __future__ import annotations


class CommandError(Exception):
    """Raised by a command handler for a user/agent-facing error."""
