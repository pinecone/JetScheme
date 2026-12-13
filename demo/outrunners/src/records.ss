;; 0x1fd0: ten six-byte entries, indexed by final section minus 21.
(define DestinationRecord (struct 'DestinationRecord '(car initials centiseconds)))
(define DestinationRecords (struct 'DestinationRecords '(entries next previous)))

(define (make-destination-records program)
  (let ((entries (make-vector 10 #f)))
    (let loop ((index 0) (address 12048))
      (if (= index 10) (DestinationRecords entries #f #f)
          (begin
            (setf! entries index (DestinationRecord (ref program address)
                                                    (rom-text program (+ address 1) (+ address 4))
                                                    (rom-u16 program (+ address 4))))
            (loop (+ index 1) (+ address 6)))))))

(define (destination-record records index) (ref (ref records 'entries) index))

(define (saved-initials bytes start)
  (let loop ((pos start) (end #f))
    (if (= pos (+ start 3))
        (and (not (eqv? end start)) (rom-text bytes start (or end pos)))
        (let ((code (ref bytes pos)))
          (cond ((zero? code) (loop (+ pos 1) (or end pos)))
                (end #f)
                ((and (= pos start) (= code 45) (= (ref bytes (+ start 1)) 45) (= (ref bytes (+ start 2)) 45)) "---")
                ((or (<= 65 code 90) (= code 32) (= code 33) (= code 46) (= code 63))
                 (loop (+ pos 1) #f))
                (else #f))))))

(define (restore-records! records bytes)
  (and (= 60 (bytevector-length bytes))
       (let loop ((index 0) (address 0) (improved? #f))
         (if (= index 10) improved?
             (let ((car (ref bytes address)) (name (saved-initials bytes (+ address 1)))
                   (time (rom-u16 bytes (+ address 4))))
               (if (and (< car 8) name (< 0 time (ref (destination-record records index) 'centiseconds)))
                   (begin
                     (setf! (ref records 'entries) index (DestinationRecord car name time))
                     (loop (+ index 1) (+ address 6) #t))
                   (loop (+ index 1) (+ address 6) improved?)))))))

(define (record-image records)
  (let ((bytes (make-bytevector 60 0)))
    (let loop ((index 0) (address 0))
      (if (= index 10) bytes
          (let* ((entry (destination-record records index)) (name (ref entry 'initials))
                 (time (ref entry 'centiseconds)))
            (setf! bytes address (ref entry 'car))
            (let letters ((pos 0))
              (when (< pos (string-length name))
                (setf! bytes (+ address 1 pos) (char->integer (string-ref name pos)))
                (letters (+ pos 1))))
            (setf! bytes (+ address 4) (modulo time 256))
            (setf! bytes (+ address 5) (quotient time 256))
            (loop (+ index 1) (+ address 6)))))))

;; Times only decrease, so the better snapshot identifies the last completed
;; write. Never truncate that file while publishing the next improvement.
(define (rotate-record-files! records)
  (let ((next (ref records 'next)))
    (setf! records 'next (ref records 'previous))
    (setf! records 'previous next)))

(define (load-destination-records program prefix)
  (let ((records (make-destination-records program)))
    (setf! records 'next (string-append prefix ".a"))
    (setf! records 'previous (string-append prefix ".b"))
    (for-each
      (lambda (path)
        (let ((port (open-input-file/maybe path)))
          (when port
            (let ((bytes (read-bytes/all port)))
              (close-input-port port)
              (when (and (restore-records! records bytes) (equal? path (ref records 'next)))
                (rotate-record-files! records))))))
      (list (ref records 'next) (ref records 'previous)))
    records))

;; 0x20d5..0x210d: the only entrant is first. A timeout has no finish
;; time even if the driver has already entered a destination section.
(define (qualifies? records section centiseconds)
  (and centiseconds (< 0 centiseconds (ref (destination-record records (- section 21)) 'centiseconds))))

(define (record-finish! records section car centiseconds initials)
  (unless (and (<= 0 car 7) (<= 1 (string-length initials) 3))
    (error "Invalid OutRunners destination record"))
  (unless (qualifies? records section centiseconds)
    (error "OutRunners finish does not improve the destination record"))
  (setf! (ref records 'entries) (- section 21) (DestinationRecord car initials centiseconds))
  (when (ref records 'next)
    (let ((port (open-output-file (ref records 'next))))
      (write-bytes (record-image records) port)
      (close-output-port port)
      (rotate-record-files! records))))
