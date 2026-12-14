;; 0xdeb6..0xdecd for one entrant: 0xdecd skips sorting when count is 1.
;; Replace the whole value so received clocks survive the leader walk.
;; 0xde70 publishes the crossing in centiseconds before the next +34.
(define GridRace (struct 'GridRace '(remaining elapsed crossing)))

(define (next-grid-elapsed race)
  (modulo (+ (ref race 'elapsed) 34) 4294967296))

(define no-time-limit? #f)

(define (advance-grid-race race)
  (GridRace (if no-time-limit? (ref race 'remaining) (max 0 (- (ref race 'remaining) 1)))
            (next-grid-elapsed race) (ref race 'crossing)))

;; 0x6ca -> 0xeab3 copies outgoing record, race clock, and fork
;; handshake bytes into received once at the start of each 30 Hz walk.
(define (receive-grid! cabinet)
  (unless (eq? 'walk (ref cabinet 'half))
    (error "OutRunners grid still waiting for interrupt"))
  (unless (ref cabinet 'copied?)
    (setf! cabinet 'received (ref cabinet 'outgoing))
    (setf! cabinet 'received-race (ref cabinet 'race))
    (setf! cabinet 'received-fork (ref cabinet 'outgoing-fork))
    (setf! cabinet 'received-event (ref cabinet 'outgoing-event))
    (setf! cabinet 'received-choice (ref cabinet 'event-choice))
    (setf! cabinet 'copied? #t))
  (ref cabinet 'received))
