-- HTTP/1.1 Pipelining script for wrk (16 pipelined requests per batch)
init = function(args)
   local path = args[1] or "/plaintext"
   local req = wrk.format("GET", path)
   local r = {}
   for i = 1, 16 do
      r[i] = req
   end
   req_batch = table.concat(r)
end

request = function()
   return req_batch
end
