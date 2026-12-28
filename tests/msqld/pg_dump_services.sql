-- SV1 (docs/reeve-services-design.md, 2): services, foreign servers of the wrapper
-- hrpc. msqld's: PostgreSQL has no such wrapper.
GRANT USAGE ON FOREIGN DATA WRAPPER hrpc TO reader;
CREATE SERVER mail TYPE 'letters' VERSION '2' FOREIGN DATA WRAPPER hrpc
    OPTIONS (interface 'acme.Mailer', address 'quic://mail.internal:4433', timeout '30 s', ca 'own');
CREATE SERVER "It's" FOREIGN DATA WRAPPER hrpc OPTIONS (interface 'o''neill.X', address 'tcp://[::1]:1');
COMMENT ON SERVER mail IS 'sends letters';
GRANT USAGE ON FOREIGN SERVER mail TO reader WITH GRANT OPTION;
CREATE USER MAPPING FOR reader SERVER mail OPTIONS (certificate 'reader');
CREATE USER MAPPING FOR PUBLIC SERVER mail;
CREATE USER MAPPING FOR CURRENT_USER SERVER "It's";
ALTER SERVER "It's" OWNER TO reader;
