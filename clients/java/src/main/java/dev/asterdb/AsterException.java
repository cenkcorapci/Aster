package dev.asterdb;

/** A request that failed. */
public final class AsterException extends RuntimeException {
  private static final long serialVersionUID = 1L;

  /** The HTTP status, or 0. */
  private final int status;

  /** For tests of code that uses this client; {@code cause} may be null. */
  public AsterException(int status, String message, Throwable cause) {
    super(message, cause);
    this.status = status;
  }

  /** The HTTP status, or 0 when no answer arrived or the request could not be sent. */
  public int status() {
    return status;
  }
}
