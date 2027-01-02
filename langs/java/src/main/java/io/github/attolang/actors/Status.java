package io.github.attolang.actors;

/** atto_status codes (src/include/atto/actor.h). */
public final class Status {
    private Status() {}
    public static final int OK = 0, IDLE = 1, INVALID_ARG = -1, ABI_MISMATCH = -2, NO_SUCH_ACTOR = -3,
        STALE = -4, NOT_IN_TURN = -5, PROTOCOL = -6, PAYLOAD = -7, BUDGET = -8, ADMISSION = -9,
        BOUNDS = -10, MAILBOX_FULL = -11, BUFFER = -12, TICKET = -13, STATE = -14, GUEST_FAULT = -15,
        NO_MEMORY = -16, NO_REPLY = -17, TIMEOUT = -18;
    public static final int RUNNING = 1, FAILED = 2, STOPPED = 3;
    public static final int CONTROL_FAILED = 1, CONTROL_STOPPED = 2, CONTROL_DEAD_LETTER = 3,
        CONTROL_UPGRADED = 4, CONTROL_ROLLED_BACK = 5;
    public static final long HOST = 0L;

    private static final String[] NAMES = {"ATTO_E_TIMEOUT", "ATTO_E_NO_REPLY", "ATTO_E_NO_MEMORY", "ATTO_E_GUEST_FAULT", "ATTO_E_STATE",
        "ATTO_E_TICKET", "ATTO_E_BUFFER", "ATTO_E_MAILBOX_FULL", "ATTO_E_BOUNDS", "ATTO_E_ADMISSION",
        "ATTO_E_BUDGET", "ATTO_E_PAYLOAD", "ATTO_E_PROTOCOL", "ATTO_E_NOT_IN_TURN", "ATTO_E_STALE",
        "ATTO_E_NO_SUCH_ACTOR", "ATTO_E_ABI_MISMATCH", "ATTO_E_INVALID_ARG", "ATTO_OK", "ATTO_IDLE"};

    public static String name(int s) {
        int i = s + 18;
        return i >= 0 && i < NAMES.length ? NAMES[i] : "ATTO_E_UNKNOWN(" + s + ")";
    }
}
