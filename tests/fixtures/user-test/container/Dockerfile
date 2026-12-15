# The container of the user test: a page that counts its visits. The count is
# in /visits, a volume. The first stage writes the page, the second serves it.
FROM busybox:1.37 AS pages
COPY visits.sh /www/cgi-bin/visits
RUN chmod 755 /www/cgi-bin/visits && echo 'It works' > /www/index.html

FROM busybox:1.37
COPY --from=pages /www /www
VOLUME /visits
EXPOSE 80
CMD ["httpd", "-f", "-p", "80", "-h", "/www"]
