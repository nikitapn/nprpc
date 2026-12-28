import Dispatch

extension DispatchSemaphore {
    /// `wait()` for async code, which Apple's SDK does not let call it directly:
    /// blocks a Dispatch thread rather than one of the concurrency pool's.
    func waitAsync() async {
        await withCheckedContinuation { continuation in
            DispatchQueue.global().async {
                self.wait()
                continuation.resume()
            }
        }
    }
}
