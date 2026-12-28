package io.github.cenkcorapci.aster;

/** A request that failed. */
public final class AsterException extends RuntimeException {
  private static final long serialVersionUID = 1L;
  private final int status;

  AsterException(int status, String message, Throwable cause) {
    super(message, cause);
    this.status = status;
  }

  /** The HTTP status, or 0 when no answer arrived. */
  public int status() {
    return status;
  }
}
