use ntex::web;
use serde::Serialize;

#[derive(Serialize)]
struct Message<'a> {
    message: &'a str,
}

#[web::get("/plaintext")]
async fn plaintext() -> web::HttpResponse {
    web::HttpResponse::Ok()
        .content_type("text/plain; charset=utf-8")
        .body("Hello, World!")
}

#[web::get("/json")]
async fn json_endpoint() -> web::HttpResponse {
    let body = serde_json::to_vec(&Message {
        message: "Hello, World!",
    })
    .unwrap();
    web::HttpResponse::Ok()
        .content_type("application/json")
        .body(body)
}

#[ntex::main]
async fn main() -> std::io::Result<()> {
    let threads = std::env::var("THREADS")
        .ok()
        .and_then(|v| v.parse::<usize>().ok())
        .unwrap_or_else(|| std::thread::available_parallelism().map(|n| n.get()).unwrap_or(1));
    let port: u16 = std::env::var("PORT")
        .ok()
        .and_then(|v| v.parse().ok())
        .unwrap_or(8080);

    web::HttpServer::new(|| web::App::new().service(plaintext).service(json_endpoint))
        .workers(threads)
        .backlog(4096)
        .bind(("127.0.0.1", port))?
        .run()
        .await
}
