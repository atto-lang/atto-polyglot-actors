package io.github.attolang.actors;

public class AttoException extends RuntimeException {
    public final int status;

    public AttoException(int status, String what) {
        super(what + ": " + Status.name(status));
        this.status = status;
    }
}
